# Windows 7 texture and vertex qualification

Failure cases to exclude before raising the PS20 profile's texture limits

* Dropped or aliased stage 1, a second copy of the first texture or the
  wrong stream stride. Use distinct nonuniform colors and opposing UVs.
* Ignoring CURRENT, using it for DIFFUSE, applying the wrong alpha operation
  or continuing after DISABLE. Verify the result in system memory.
* Aliasing sampler state, incorrect address modes or computing derivatives
  from the wrong texture. Preserve each texture's pitch and XRGB behavior.
* Accepting undeclared shader inputs, duplicating a declaration or indexing
  past the available texture set. Validate every index before shifting.
* Binding one surface twice must not recursively lock it. A later map
  failure, rejected primitive or draw failure must release every map once.
  Reject feedback from an active render target.
* Textured work or varying shader inputs must never enter the opaque
  flat-color queue. Keep the CPU fallback and native receipts independent.
* An untextured pixel shader can still read t1. Put the grid's red and
  green channels only in TEXCOORD1. A missing coordinate must fail the
  readback even when the queue returns valid coverage.
* A missing COM1 tail can hide the 9Ex result. Keep the completion marker
  mandatory and leave time to drain the bridge between groups of lines.
* The queue peak is sampled at retirement. Later submissions from the
  same draw can already be in flight. Reject a decreasing peak, a peak
  above four or a new peak that requires work beyond the draw boundary.
* A CPU-only pass, device enumeration, shader creation or theme activation
  cannot establish GPU execution or live Aero. Exercise the Windows runtime
  on disposable media and retain both the color checks and GPU receipts.

Use the PS20 lab build and package with `--ps20 --queue-stress`. The
disposable verification script sends two opposing UVs into 2x1 textures,
first with SELECTARG1/ADD and then with a ps_2_0 program sampling s0/s1.
Each half must have its own expected RGB on every row. A separate grid of 16 draws
paints 1,024 4x4 tiles with 128 distinct stripes, wrapping the queue.
The D3DCHECK watchdog allows up to 90 seconds in this mode only.

Replay the Windows serial capture with `receipt.py SERIAL --require-shader
--require-linear --require-depth --require-stress`. Add `--bench LOG
--require-queue` for the accelerated emulator, or `--board RECEIPT
--previous BEFORE --require-queue` for a physical RAM trial. These require
per-fence backend masks as well as the Windows readbacks. Check
`--require-aero` independently. The grid exercises the opaque queue.
The two-stage, depth and stencil paths run in the CPU rasterizer.

## Eight-input qualification

Before increasing the PS20 limits, check for dropped high sampler indices,
aliasing between bindings, a repeated coordinate set, truncated FVF stride,
missing CURRENT accumulation, and stale output from an earlier draw. Bind
eight two-texel images with independent bit weights, alternating UV direction
and a cleared background. Require both fixed-function and compiled shader
paths to reproduce the expected image across all 16,384 pixels. Preserve
the two-input and sampler-filter cases. Shared texture handles must map
once, with the sampler state still selected by stage. Clipping, perspective
division, gradients, point/line setup and the constant-input triangle path
must all preserve high coordinate sets. Out-of-range register numbers must
fail validation before shifts or indexing. A passing draw is insufficient
to claim Aero without live compositor readback.

## Feature-level input and blit checks

Packed vertex data can fail through an incorrect stream stride, component
order, sign extension, normalization, or use of a default Z/W. Combine all
four packed formats in one VS and read back the complete target. For a
2x2 to 128x128 linear stretch, use independent red and green ramps and
check the clamped half-texel borders. A point lookup, stale surface,
one-axis interpolation, bad stride, or swapped channels must fail.
