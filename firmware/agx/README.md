# Glass7 Opt-In Offline J516c AGX Firmware Self-Test (`firmware/agx`)

For the 16-CPU Windows 7 [desktop presentation trial](present/),
use the standalone firmware tools. This page describes the separate
single-CPU self-tests that finish before guest startup.

Standalone opt-in offline **J516c (T6031 / Mac15,9 / M3 Max / G15C)** AGX
firmware self-test overlay for **Glass7** (Windows Vista SP2 / 7 SP1 / 8.1
x64 under Mu `AuroraCsm`).

Built strictly from public sources with **zero** dependency on sibling legacy
Glass repositories (`GlassXP` or `Glass9x`), **zero** external blobs, and
**zero** edits to Glass7 Windows drivers or parent's offline overlay.

## Scope & Execution Model

When composed onto a fresh private copy of Glass7's offline single-CPU overlay:

1. **Single-shot BSP self-test before guest startup**: Runs once inside
   `AuroraCsmUefiHost.c` (`G7AgxSelfTest(H)`) after `G7Mount(H)` succeeds and
   strictly before `RestartGuest:` (warm guest reboots never re-enter AGX).
2. **Disposable single-CPU offline NT6 gate**: Refuses execution unless
   `H->NumVcpus == 1`, `H->UsbHddBlk == NULL`, `H->AuraXferBase != 0`,
   `!H->CsmNicEnable && !H->HostSnpReady`, and the boot media is strictly
   disposable HvXfer media (`glass7.hdd` volatile RAM pool or read-only
   `glass7.iso`).
3. **Fail-closed J516c hardware/firmware admission**: Validates live ADT
   `/chosen/chip-id == 0x6031`, `/chosen/board-id == 0x46`, exact SGX/ASC MMIO
   windows (`0x408000000`/`0x2000000`, `0x40a400000`/`0x6c000`), pinned T6031
   G15C RTKit UUIDs (26B123/v27.2 `-3514.41.` or 26C60/v27.3 `-3514.60.`) +
   read-only `gfx-text` header verification, all 7 iBoot carveouts (disjoint
   from each other, from MMIO, and from UEFI conventional RAM via
   `GetMemoryMap()`; `gfx-data` is never mapped), `AT S1E1` + `PAR_EL1`
   identity/Normal-NC (`MAIR 0x44`) verification, and a non-recycling
   1632 MiB (`1600 MiB` Normal-NC DMA + `32 MiB` cached host tail)
   `EfiReservedMemoryType` pool.
4. **Bounded real GPU submission + verified CPU readback** (selected via `--mode`):
   - `--mode render` *(default)*: Boots RTKit (`agxw_g15_boot_run`), maps and
     verifies all 266 user 42/42 UAT pages pre- and post-`agxw_g15_job_open()`,
     compiles and submits 2 real G15C AGX3B TA+FS render passes of a 128×128
     BGRA8 triangle with inverted foreground/background colors (Red-on-Blue then
     Blue-on-Red, bounded 10 s / 200,000-poll timeout each), and verifies all
     `32,768` readback pixels on CPU (`[G7AGX] render-pass`).
   - `--mode depth`: Maps and verifies 526 user UAT pages (266 base + 260
     GPU-tiled `Z32_FLOAT` ZLS pages + adjacent unmapped guards), runs 3 passes
     (LESS occlusion, ALWAYS control, cross-pass ZLS load with `0.0f` clear
     trap), and verifies all `49,152` color pixels AND `49,152` GPU-tiled
     `Z32_FLOAT` words (`[G7AGX] depth-pass`).
   - `--mode boot-only`: Boots RTKit and verifies `gpu.running`, then powers off
     without submitting GPU work (`[G7AGX] boot-only-pass`).
5. **Unconditional clean GPU power-off before Windows runs**: Always invokes
   `agxw_g15_boot_gpu_off()` before returning from `G7AgxSelfTest(H)` (and
   keeps idempotent `g7_agx_stop()` before `CloseLegacyPower(H)`). The GPU is
   already powered off when `CsmMachineInit` and the Stage-1 TTBR0 MMIO guard
   (`>= 0x400000000`) run, and `GXP_BUILD_CAPS` remains `0x3u` (`GXP_CAP_GPU`
   stays `0`).

## Offline Build Recipe

Use fresh private directories outside all Git repositories. Inputs are read-only.

```sh
umask 077

# 1. (Optional) Precompile and cache real G15C AGX3B shaders from public Mesa
#    (LLVM-free; uses Homebrew glslangValidator, spirv-val, meson, ninja).
python3 -B firmware/agx/render/compile_g15c_render.py \
  --mesa-src "$MESA" \
  --mesa-cache "$PRIV/mesa-cache" \
  --out "$PRIV/shaders"

# 2. Compose the opt-in offline AGX self-test overlay onto a fresh private copy
#    of Glass7's offline single-CPU overlay (--mode render | depth | boot-only).
python3 -B firmware/agx/compose.py \
  --source "$MU_NT5_EXPORT" \
  --offline-overlay "$OFFLINE_OVERLAY" \
  --glass "$AURORASILICON" \
  --mu "$MU" \
  --shader-dir "$PRIV/shaders" \
  --mode render \
  --out "$PRIV/agx-render"

# 3. Build Mu from a dedicated disposable checkout at pinned commit f7f88f02...
#    with all 5 ANS storage options OFF and wireless OFF (offline self-test).
test "$(git -C "$MU_BUILD" rev-parse HEAD)" = f7f88f02b73211e4451894990981be99b3d84dab
cp -R "$MU_NT5_EXPORT/Silicon/." "$MU_BUILD/Silicon/"
cp -R "$PRIV/agx-render/overlay/." "$MU_BUILD/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/"
(cd "$MU_BUILD" && Tools/mu-build j516c --with csm --without storage --without wireless)
```

For `--mode boot-only`, omit step 1 and `--shader-dir`. You may also pass
`--mesa-src "$MESA"` directly to `compose.py` instead of precompiling shaders.

## Offline E2E Verification

```sh
python3 -B firmware/agx/verify_agx.py \
  --source "$MU_NT5_EXPORT" \
  --offline-overlay "$OFFLINE_OVERLAY" \
  --glass "$AURORASILICON" \
  --mesa-src "$MESA" \
  --mu "$MU" \
  --report "$PRIV/agx-verify.json"
```

See [FAILURE_MODES.md](FAILURE_MODES.md) for the documented failure model.

## Firmware volume size

Check the decompressed FVMAIN size alongside the compressed firmware size.
On J516c, a 66,741,120-byte FVMAIN stopped in PrePi before the DXE core
could load, despite the final flash image fitting. Moving the 1 MiB disk
index into the volatile disk allocation reduced the volume to 65,692,544
bytes. ISO-only sessions do not need this index. Treat these as measurements
of the tested builds, not a platform size limit.

## Licensing

- New Glass7 AGX self-test sources under `firmware/agx/` are licensed under
  `SPDX-License-Identifier: MIT`.
- Referenced upstream `AuroraSilicon/drivers/AppleAgxWddm/core` and public
  Aurora Mesa sources are MIT-licensed and used strictly by reference at build
  time (never vendored).
- Upstream Mu `AuroraCsm` files retain their `BSD-2-Clause-Patent` headers.
