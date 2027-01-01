# Native Windows triangle trial on J516c

This experiment uses the Apple vertex, tiler and fragment hardware. The
installed Windows session stays on its regular display driver. Only
the paired RAM guest may request a draw. Windows never supplies shaders,
GPU addresses, dimensions or a destination pointer. The firmware
owns a fixed 128×128 offscreen target. The Windows driver expands a lossless
two-color readback into the locked render target. The rest of the pipeline
still uses the software implementation.

For hardware vertex processing and a compiled D3D9 shader pair, use the
[combined SM2 profile](SHADER_TRIAL.md). The legacy triangle-only bundle
does not advertise the SM2 mailbox operation.

## Failure modes and proof

* A nonmatching board, firmware, bundle, or missing power session must leave
  the mailbox disabled. Complete both reference draws before advertising it.
* Reject out-of-range positions, unsupported states and nonopaque colors.
  Copy the bounded input under the device lock. No scheduler or firmware
  lock may be held while polling a GPU job. The BSP alone owns the queue.
* Serialize MMIO accesses and check each caller and completion fence.
  Never read partially published results. A timeout cannot recycle a
  pending job. Failed or corrupt submissions disable the path.
* Require a post-boot retirement and validated pixels for each requested
  shape, independent Windows pixel readback, Present, power release,
  parked APs and an unchanged guest disk. A CPU fallback, pre-boot self-test
  or desktop conversion cannot count as a native Windows draw.

## Repeating the test

Use the signed, disposable Windows 7 SP1 media described in the
[WDDM guide](../../drivers/graphics/wddm/README.md). Build the x64
driver with `PS20=1` and package with `--ps20`. The plain build does
not implement the escape. Retain a cold boot on a host without the
mailbox as the negative control. Both API pixel checks should still pass
through the CPU, with no completed GPU sequence.

Build the Aurora host with `tools/console/build_host.py --wddm-irq
--triangles` and the usual source and output directories. Boot the same
read-only disk using the host's 16-CPU COW runner. Save the serial stream
and host log separately. On the J516c use the pinned G15C render bundle
from `firmware/agx/render/compile_g15c_render.py`. Pass the same
`--agx-triangle GLASS SHADERS --wddm-irq --trial-console --worker-wake
--adaptive-cooling --ide-only` to both firmware preparation and NVMe
pairing with trial timing and RAM capture. The GPU owns only the
offscreen target in this profile. The CPU handles scanout.

From the repository root, replay the collected artifacts with

```sh
check=drivers/graphics/wddm/receipt.py
python3 "$check" cold.log --require-shader
python3 "$check" com.log --bench bench.log --require-shader --require-native
python3 "$check" guest.bin --board receipt --previous before-ram.bin --require-shader --require-native
```

The two triangles share a diagonal. The verifier rebuilds the full binary
masks independently using the D3D9 pixel-center convention and checks
the color, area and fingerprint reported at both ends of each draw. Add
`--require-aero` to measure composition and visible transparency separately.
A host Metal pass exercises the transport and API. Physical qualification
requires the J516c firmware log and the matching Windows capture.

The signed test must also retire all eight draws from G7D3D in order.
These exercise two colored quads, an offset triangle, a shader quad and
a separate 9Ex triangle. Since the shader quad has uniform inputs, the
CPU computes its color once per triangle. This does not qualify arbitrary
Windows shader execution on the Apple GPU. The lab limits each boot to 4,096 triangles and 192 submissions.
It rejects nonuniform colors, varying shader UVs, textures, depth,
stencil, blending, alpha tests, fog and partial channel writes.

## Combined RAM profile

Use the same public Glass path for both `--agx-present GLASS PRESENT`
and `--agx-triangle GLASS RENDER` during preparation and pairing. Retain
all other RAM safeguards. One firmware job owns compute and render queues.
The BSP switches the isolated GPU address spaces only after retirement.
This serializes access to the hardware while the guest can post more work.
Presentation verifies the converted output and copies it to GOP. It still
uses the CPU for that copy and for expanding the offscreen coverage.

For the extended Windows workload, package with `--ps20 --queue-stress`.
Add `--require-depth --require-linear --require-stress` to the replay
commands. Add `--require-queue` for Metal and `--require-combined` for
the board. This demands verified frames in the actual Windows mode as
well as the ordered rendering receipts. Check live Aero separately.
