# G15C triangle rendering on J516c

The [Windows trial](../TRIANGLE.md) uses a fixed Mesa AGX3B shader
bundle and a private firmware render target. The G15C geometry and
fragment queues run on the M3 Max. The optional [combined profile](../TRIANGLE.md#combined-ram-profile)
uses one job with separate GPU address spaces for the overlapping render
and presentation ranges. It switches spaces at retirement boundaries. Only the RAM profile exposes the
triangle mailbox to Windows.

The RAM trial starts with
`g7_render_submit_init` and two reference draws. Every subsequent
`g7_render_submit_frame` checks the command and backing memory before
submission, matches the retired tag and generation, and limits the
wait after preflight to 500 ms. A terminal fault prevents subsequent
submissions. See the [failure model](FAILURE_MODES.md).

## Firmware memory layout

The encoder uses 16 KiB pages. Unmapped guards separate the fixed
regions. The Windows process cannot choose the addresses or upload
code.

| Span | GPU VA | Size | Pages | Access | Purpose |
| --- | --- | --- | --- | --- | --- |
| VDM | `0x10_0080_0000` | 16 KiB | 1 | GPU RW | Compact VDM stream, PPP bind states, selectors, scissors, dbias, OQ |
| DATA | `0x40_0000_0000` | 64 KiB | 4 | GPU RW | VS uniform ptr, BG clear RGBA, Gen9 linear PBE, linked VIT, vertex buffer |
| COLOR | `0x60_0000_0000` | 4 MiB | 256 | GPU RW | Linear BGRA8/RGBA8 RT0 (up to 1280x800, 16-B stride) |
| DEPTH *(opt)* | `0x68_0000_0000` | 4.0625 MiB | 260 | GPU RW | GPU-tiled uncompressed `Z32_FLOAT` ZLS backing |
| USC_HELPER | `0x100_0000_0000` | 16 KiB | 1 | GPU UX | G15C USC helper base page |
| USC_CODE | `0x100_0010_0000` | 64 KiB | 4 | GPU UX | 4 Ioto programs (`+0x0..+0xfff`) + 4 AGX3B code containers (`+0x1000..`) |

Total user pages: `266` (render) or `526` (depth).

## Offline verification

Set `AURORASILICON`, `MESA`, `MU`, `MU_EXPORT`, and `PRESENT_SHADERS` to the
corresponding public checkouts and compiled desktop present shader bundle.
Use a private output directory outside the repository for `PRIV`.
The compiler needs Python with Mako and PyYAML, the Mesa build tools,
the shader tools and LLVM.

```sh
python3 -B firmware/agx/render/compile_g15c_render.py \
  --mesa-src "$MESA" --mesa-cache "$PRIV/mesa-cache" \
  --out "$PRIV/render-shaders"
python3 -B firmware/agx/verify_combined.py \
  --source "$MU_EXPORT" --glass "$AURORASILICON" \
  --mesa-src "$MESA" --mu "$MU" \
  --present-shaders "$PRESENT_SHADERS" \
  --render-shaders "$PRIV/render-shaders" \
  --mesa-cache "$PRIV/mesa-cache" \
  --report "$PRIV/combined-verify.json"
```

`firmware/agx/verify_combined.py` verifies deterministic shader compilation,
Mode 4/5/6 EDK2 AArch64 object compilation and dual-order `lld-link`,
dual-VM 42/42 UAT + software ASID-TLB + real Peterson TTBAT replacement,
all 5 Mesa AGX3B render stream validators, HAL200 CDM compute decoding,
12 fault-injection tests (`firmware/agx/e2e_combined_host.c`), `pair.py`
policy gates, and synthetic `G7RAM1` receipt validation. Single-CPU Mode 1–3
render and depth/Z32F self-tests plus negative `compose.py` gates are verified
by `firmware/agx/verify_agx.py`. The host harnesses model the device; their
pixel output cannot establish physical rendering. The Windows mailbox uses the
`G7AGX` records from the firmware host.

## Hardware verification

Retain the previous RAM record before boot. After the RAM guest exits,
check the new record with both verifiers. The first command checks
firmware timing, power, completion and the two D3DCHECK masks. The
second compares all ten draws with the Windows serial capture and
reference geometry.

```sh
python3 -B firmware/agx/render/verify_trial_receipt.py "$LAB/receipt" \
  --previous "$LAB/before-ram.bin" --min-trials 10 --require-d3d-pair
python3 -B drivers/graphics/wddm/receipt.py "$LAB/guest.bin" \
  --board "$LAB/receipt" --previous "$LAB/before-ram.bin" \
  --require-native --require-shader
```

Use `--require-linear` on newer PS20 packages to verify texture filtering
separately. Use `--require-aero` for desktop composition.
