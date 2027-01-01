# Multi-M-Series Apple Silicon Bring-Up Guide (M1–M6)

Glass7 maintains **one portable x64 driver set, one fail-closed board admission
catalog, and one ADT-driven profile/preflight pipeline** across Apple Silicon
M1 through M6 hardware and Windows Vista SP2 (6.0.6002), Windows 7 SP1
(6.1.7601), and Windows 8.1 Update (6.3.9600) x64 guests.

J516c (MacBook Pro 16" M3 Max, `t6031`, board `0x46`) is currently the only
**`qualified`** target. All other M1–M6 boards fail closed until explicitly
opted in for staged bring-up and qualified on real hardware. For J516c-specific
session recipes, see [j516c.md](j516c.md).

---

## 1. Shared NT 6.0–6.3 x64 Driver Design

Every Glass7 kernel driver and Ring-3 utility compiles into a single PE32+
binary targeting **Windows Vista SP2 (`6.0.6002`)**, **Windows 7 SP1
(`6.1.7601`)**, and **Windows 8.1 Update (`6.3.9600`)** x64 (plus NT `6.2.9200`
compatibility):

- **PE Floor & Zero CRT**: All MinGW-w64 binaries build with `-ffreestanding
  -nostdlib` and `--subsystem,{native|console|windows}:6.0` (OS and subsystem
  versions pinned to `6.00`); WDK WDDM/OpenGL targets link with
  `/subsystem:native,6.00` or `/subsystem:windows,6.00` and `/version:6.00`.
  Static imports stay strictly within Vista 6.0 inbox DLLs (zero CRT/UCRT).
  True OS detection uses `ntdll!RtlGetVersion` (via
  [gxp_os.h](../include/gxp_os.h)) to avoid Windows 8.1 `GetVersionEx` version
  lies.
- **Dynamic DISPI & CVT-RB Panel Modes (`G7W11.SYS` and `G7VBE.SYS`)**:
  - **WDDM (`G7W11.SYS`, [modes.inc](../drivers/graphics/wddm/modes.inc))**:
    Reads the live Bochs DISPI `XRES`/`YRES` registers at adapter start and
    dynamically adopts genuine non-BIOS Apple panel modes (for example
    `1280x832`, `1440x932`, `1512x982`, `1728x1117`, `2240x1260`) on Glass7
    hardware while preserving `800x600` on generic BIOS boots. Non-800x600
    modes synthesize CVT reduced-blanking virtual timing (`w + 160` total H,
    `h + 33` total V at 60 Hz, 8-pixel width alignment, bounded to
    `640x480..4096x4096`).
  - **3-Primary Segment 1 VRAM Budget (Windows 8.1)**: Because Windows 8/8.1
    DWM allocates triple-buffered primaries out of the 16 MiB Segment 1 BAR0
    aperture (`a->bytes`), `g7_os_needs_three_primaries()` checks
    `RtlGetVersion` (`NT >= 6.2`) and requires `w * h * 4 * 3 <= a->bytes` for
    panel modes on Windows 8/8.1 (versus 2 primaries on Vista/Win7, and 3
    primaries for standard modes everywhere), preventing Segment 1 OOM on
    high-resolution panels. On Vista SP2 (WDDM 1.0), `G7QueryAdapterInfo`
    additionally exposes a 3rd 64 MiB `PopulatedFromSystemMemory` segment so
    Vista `dwmapi.dll` meets its Aero Glass video-memory threshold without
    altering the Win7/Win8.1 2-segment layout.
  - **Opt-In XPDM (`G7VBE.SYS`, [miniport.c](../drivers/graphics/vbe/miniport.c))**:
    For NT 6.0/6.1 XPDM testing, `G7VbeBuildModeTable()` reads live boot DISPI
    `XRES`/`YRES`, verifies 8-pixel width alignment and
    `Stride * Height <= VramSize`, and appends the live Apple panel mode to the
    mode table dynamically without recompiling.
- **Runtime M1–M6 `GL_RENDERER` (`G7OGL.DLL`, [g7ogl.c](../drivers/graphics/opengl/g7ogl.c))**:
  On first `glGetString(GL_RENDERER)`, `G7OGL.DLL` queries `\\.\Glass7` via
  `GXP_IOCTL_INFO` (caching the result atomically via
  `InterlockedCompareExchangePointer`) and maps `info.chip` to the matching
  M1–M6 AGX renderer string (`0x8103` `G13G` through `0x6002` `G13D`, `0x8112`
  `G14G` through `0x6022` `G14D`, `0x8122` `G15G` through `0x6032`/`0x6034`,
  `0x8132` `G16G` through `0x6041` `G16C`, `0x8142` `G17G`, `0x6050` M5
  Pro/Max `G17`, and `0x8152` `G18G`), falling back cleanly to
  `"Glass7 Apple Silicon AGX"` when the bridge is absent.
- **Dynamic 0/1/2-Fan & Laptop/Desktop SMC/WMI Validation**:
  - [G7SMC.EXE](../drivers/smc/g7smc.c), [G7POWER_WMI.EXE](../drivers/smc/g7power_wmi.c),
    and [G7REPORT.EXE](../tools/g7report.c) query `GXP_IOCTL_BOARD_CAPS` (with
    `GxpLookupBoard()` fallback) for `fan_count` (`0`, `1`, or `2`) and
    `board_caps` (`GXP_BOARD_CAP_PANEL`, `GXP_BOARD_CAP_BATTERY`,
    `GXP_BOARD_CAP_TRACKPAD`, `GXP_BOARD_CAP_KBD_BL`).
  - Required `G9SM` SMC validity bits are computed dynamically: `B_SOC`
    (`0x0010`) always; battery/AC/charging/battery-temp bits only when
    `GXP_BOARD_CAP_BATTERY` is set; fan 0 (and policy/max) iff
    `fan_count >= 1`; fan 1 (and max) iff `fan_count >= 2`. On J516c (2 fans +
    battery) this reproduces the exact `0xD1` (`G7REPORT`) / `0x03FF` (`G7SMC`)
    contract while allowing fanless Airs (`fan_count == 0`) and single-fan
    desktops (Mac mini, `board_caps == 0`) to validate cleanly.
  - `G7POWER_WMI.EXE` reports `not_applicable` cleanly for battery, panel
    brightness (`\\.\LCD`, WMI `WmiMonitorBrightness`, `GXP_IOCTL_PANEL_*`),
    and keyboard backlight (`\\.\AppleKbdBacklight`) on desktop Macs, and
    `G7REPORT.EXE` gates its `G9TP` trackpad check on `GXP_BOARD_CAP_TRACKPAD`.

---

## 2. Fail-Closed Board Admission (`gxp_boards.h` & `GXP_IOCTL_BOARD_CAPS`)

Ring-0 (`G7.SYS` in [bridge.c](../drivers/bridge/bridge.c)) and Ring-3 tools
share [gxp.h](../include/gxp.h), [gxp_boards.h](../include/gxp_boards.h), and
[gxp_boards_gen.inc](../include/gxp_boards_gen.inc).

### Admission Rules (`GxpBridgeBoardEx` / `GxpPanelBoardEx`)

| Qualification Enum | Boards | Admission Requirement |
|---|---|---|
| `GXP_QUAL_QUALIFIED` | 1 (`j516c`: `0x6031` / `0x46`) | Admitted by default with `GXP1` `fields[6] == 0`. |
| `GXP_QUAL_EXPERIMENTAL` | 21 live-ADT-verified M1–M6 boards | Refused by default; admitted **only** when firmware explicitly sets `GXP_FLAG_BRINGUP_OPTIN` (`1u << 0`) in `GXP1` `fields[6]`. |
| Unknown / Unlisted | Any other `(chip, board)` or unknown `fw_flags` bits | **Always refused** (`STATUS_NO_SUCH_DEVICE` in `G7.SYS`), even if `GXP_FLAG_BRINGUP_OPTIN` is set. |

- **Zero board-renaming hacks**: Firmware and drivers never spoof another Mac
  as `0x6031/0x46`. Every admitted board carries its real `(chip, board)` tuple
  and exposes its capabilities through `GXP_IOCTL_BOARD_CAPS` (`GXP_READ(0x807u)`),
  a fixed 32-byte `METHOD_BUFFERED` `GXP_BOARD_CAPS` structure shared cleanly
  between native AMD64 and 32-bit WOW64 clients:
  `{ version, size, qual, fan_count, gpu_gen, gpu_variant, board_caps, flags }`.
- **Panel control gating**: `GXP_IOCTL_PANEL_STATUS` and `GXP_IOCTL_PANEL_STEP`
  additionally require `GxpPanelBoardEx()` (`GXP_BOARD_CAP_PANEL` set), failing
  closed with `STATUS_NOT_SUPPORTED` on desktop Macs.

### 22 Live-ADT-Verified M1–M6 Boards (`include/gxp_boards_gen.inc`)

| Family | SoC (`chip_id`) | Boards (`slug`, `board_id`, fans, form factor, GPU) |
|---|---|---|
| **M1** | `t8103` (`0x8103`), `t6000` (`0x6000`) | `j313` (`0x26`, 0f laptop G13G), `j274` (`0x22`, 1f desktop G13G), `j316s` (`0x0a`, 2f laptop G13S) |
| **M2** | `t8112` (`0x8112`), `t6020` (`0x6020`) | `j413` (`0x28`, 0f laptop G14G), `j473` (`0x24`, 1f desktop G14G), `j414s` (`0x04`, 2f laptop G14S) |
| **M3** | `t8122` (`0x8122`), `t6030` (`0x6030`), `t6031` (`0x6031`) | `j615` (`0x32`, 0f laptop G15G), `j514s` (`0x04`, 2f laptop G15S), `j516s` (`0x06`, 2f laptop G15S), **`j516c`** (`0x46`, 2f laptop G15C — **`QUALIFIED`**) |
| **M4** | `t8132` (`0x8132`), `t6040` (`0x6040`), `t6041` (`0x6041`) | `j713` (`0x2c`, 0f laptop G16G), `j773g` (`0x2a`, 1f desktop G16G), `j614s` (`0x04`, 2f laptop G16S), `j616s` (`0x06`, 2f laptop G16S), `j773s` (`0x02`, 1f desktop G16S), `j616c` (`0x06`, 2f laptop G16C) |
| **M5** | `t8142` (`0x8142`), `t6050` (`0x6050`) | `j813` (`0x24`, 0f laptop G17G), `j815` (`0x26`, 0f laptop G17G), `j714s` (`0x08`, 2f laptop G17S), `j716c` (`0x0e`, 2f laptop G17C) |
| **M6** | `t8152` (`0x8152`) | `j804` (`0x22`, 0f laptop G18G), `j873g` (`0x24`, 1f desktop G18G) |

---

## 3. ADT-Driven Target Profiles & Offline Preflight (`tools/boardgen/`)

Hardware geometry and subsystem traits live in declarative `glass7.target.v2`
JSON profiles under [targets/boards/](../targets/boards/README.md) validated
against [targets/schema.json](../targets/schema.json) (legacy
[targets/j516c.json](../targets/j516c.json) in `aura.windows.boot.v1` format is
preserved untouched for backward compatibility). Fifteen representative M1–M6
laptop profiles (`j313` through `j804`) are checked in.

### Adding a New Mac Target

All external repositories (`adt-collection`, Linux DTS) are supplied strictly
via CLI flags—never hardcoded in scripts:

```sh
# 1. Extract a board profile from a live ADT dump (preferred over extracted IPSW templates)
python3 -B tools/boardgen/adt_extract.py \
  --adt-dir "$ADT_COLLECTION" \
  --linux-dts-dir "$LINUX_DTS_APPLE" \
  --out-dir targets/boards \
  --board <slug>

# 2. Run offline hardware-safety preflight and emit a verifiable receipt
python3 -B tools/boardgen/preflight.py targets/boards/<slug>.json \
  --receipt "$OUT/<slug>.preflight.json"

# 3. Optional: cross-check an AGX/Mu overlay manifest and compiled shader manifest
python3 -B tools/boardgen/preflight.py targets/boards/<slug>.json \
  --overlay-manifest "$OUT/overlay-manifest.json" \
  --shader-manifest "$OUT/shader-manifest.json" \
  --require-qualified \
  --receipt "$OUT/<slug>.qualified.preflight.json"

# 4. Run the full 15-board + 13-negative-injection E2E boardgen verifier
python3 -B tools/boardgen/verify_boardgen.py \
  --adt-dir "$ADT_COLLECTION" \
  --linux-dts-dir "$LINUX_DTS_APPLE" \
  --out "$OUT/boardgen"
```

When onboarding a new live-ADT-verified board, add its `(chip, board)` entry to
[include/gxp_boards_gen.inc](../include/gxp_boards_gen.inc) as
`GXP_QUAL_EXPERIMENTAL` (and, if bringing up AGX, mirror the ADT-derived
descriptor in
[g7_agx_soc_contract.c](../firmware/agx/host/g7_agx_soc_contract.c) and
[G7AgxHost.inc](../firmware/agx/host/G7AgxHost.inc) as
`G7_AGX_QUAL_UNVERIFIED`). Note that `extracted/` IPSW ADTs leave `/chosen`
fields redacted (`board_id: null`, `board_id_verified: false`) and contain
unpruned die templates (for example `t6050-j716c` lists 36 CPUs in
`extracted/27.3` vs 18 in `live/27.2`); `preflight.py` refuses `"qualified"`
unless `adt_source.kind == "live"` and `identity.board_id_verified == true`.

### Cross-Generation Hardware Differences Guarded by `preflight.py`

See [BOARDGEN_FAILURE_MODES.md](../tools/boardgen/BOARDGEN_FAILURE_MODES.md)
for the full failure register (`FM-BG-01`..`FM-BG-16`). Key hardware
divergences enforced fail-closed by [preflight.py](../tools/boardgen/preflight.py):

| Subsystem | Cross-Generation Divergence | Preflight Guard |
|---|---|---|
| **PA / `dram-base`** | **36-bit** `0x800000000` (`phys_limit = 1<<36`) on M1/M2 base (`t8103`, `t8112`) vs **42-bit** `0x10000000000` (`phys_limit = 1<<42`) on all Pro/Max (`t6000`–`t6050`) and M3–M6 base (`t8122`, `t8132`, `t8142`, `t8152`). | Verifies exact `(pa_bits, dram_base, phys_limit)` per SoC and checks all 16-KiB-aligned `reserved_memory` regions fit inside `[dram_base, phys_limit)`. |
| **`/arm-io` range0 & HvXfer doorbell** | `0x200000000` on most SoCs vs **`0x210000000`** on M3 (`t8122`), M3 Pro (`t6030`), and M5 (`t8142`). | Enforces `xfer.doorbell == mmio.arm_io_range0.base` and per-SoC expected range0 base. |
| **MMIO Guard Quirk vs M4 Pro/Max `disp0`** | J516c (`t6031`) guards `[0x400000000, 0x400004000)` via `j516c-mmio.patch` (`disp0` is at `0x384000000`). On M4 Pro (`t6040`/`j614s`) and M4 Max (`t6041`/`j616c`), **live `disp0` starts at `0x400000000`** (`size = 0x4000000`). | Checks every `mmio_guard_quirks` interval against all live MMIO windows (`disp0`, `dcp`, `sgx`, `asc`, `asc1`, `ans`, `smc`, extra display windows) and rejects any overlap; `prepare.py` also refuses `0x400000000` guard on `0x6040`/`0x6041` or overlapping `disp0`. |
| **GPU ASC Size, ASCWrap & Nub Path** | M1–M3 `0x6c000` (`ascwrap-v4` on M1/M2, `v6` on M3); M4–M5 `0x88000` (`v6`, dual-ASC `gfx-asc` + `gfx1-asc` on M5); M6 `t8152` `0x74000` (`ascwrap-v8` post-office, dual-ASC). Firmware nub path varies between `/arm-io/gfx-asc/iop-gfx-nub` and `iop-gfx-nub0`. | Enforces per-SoC `(asc_size, ascwrap_version, dual_asc)`, `asc1` presence/size parity, valid nub path regex, and optional `--shader-manifest` `(chip, isa_encoding)` match (`AGX2` vs `AGX3B`). |
| **Thermal SMC Fan Mode Keys** | Fanless (`[]`) on MacBook Air (`j313`, `j413`, `j813`); uppercase `F0Md`/`F1Md` on M1–M4 & M6 fanned Macs; **lowercase `F0md`/`F1md`** on T6050 (`j716c`, M5 Max). | Verifies `len(smc_fan_mode_keys) == fan_count` and requires lowercase `F0md`/`F1md` strictly on `t6050` and uppercase `F0Md`/`F1Md` elsewhere. |
| **Input / MTP Transport** | M1: `spi-hid` (`spi1`/`ipd`); M2–M5: `dockchannel-mtp`; M6 (`j804`): `iop-mtp` (`mtp` `ascwrap-v8`, no DockChannel). | Enforces consistency between `mtp_transport`, `has_dockchannel_mtp`, and `has_iop_mtp`. |
| **Audio Controller & Speaker Safety** | M1–M3: `mca0` (`mca`); M4–M6: RTKit `iop-audio-controller`. Unclamped speaker amps boot at +21 dBV / 0 dB DVC and risk voice-coil damage without thermal I/V leasing. | Pins `amp_hw_unmute = false` and `safety_profile = null`. Fails closed if `amp_hw_unmute == true` without `qualification == "qualified"` AND a complete verified safety profile (`thermal_lease_required == true`, `dc_blocker == true`, `max_gain_dbv <= 18.5`, `dvc_floor_db <= -20.0`). |
| **Wireless Controller** | M1–M4: Broadcom PCIe (`bcm4378`/`bcm4387`); M5–M6: Apple Centauri / N1 (`centauri-control`, `centauri-alpha`, `centauri-beta`). | Enforces `boot.n1 == "disabled"` on Broadcom boards. |
| **Display Alignment & Volatile ANS** | Panel width must be 8-pixel aligned (`<= 8192x4608`). Volatile trials must never expose internal NVMe. | Enforces `native_width % 8 == 0`, framebuffer bounds, and all 5 Project Mu `BLD_*_NTASI_*ANS*` defines strictly `"FALSE"` in both board profile and `--overlay-manifest`. |

---

## 4. Multi-SoC AGX Layer & Target-Aware Firmware Preparation

### Multi-SoC AGX Validation Contract

[g7_agx_socs.h](../firmware/agx/include/g7_agx_socs.h) and
[g7_agx_soc_contract.c](../firmware/agx/host/g7_agx_soc_contract.c) define a
pure freestanding (zero-MMIO, zero-FP, zero-heap) descriptor table and
validator covering all 15 representative M1–M6 SoCs across five backend
families:

- `G7_AGX_BACKEND_G14` (M1/M2 G13/G14 single-ASC `ascwrap-v4`)
- `G7_AGX_BACKEND_G15` (M3 G15 & M4 base `t8132` single-ASC `ascwrap-v6`)
- `G7_AGX_BACKEND_G16X` (M4 Pro/Max `t6040`/`t6041` single-ASC `ascwrap-v6`)
- `G7_AGX_BACKEND_AGX3_DUAL` (M5 `t8142`/`t6050` dual-ASC `ascwrap-v6`)
- `G7_AGX_BACKEND_G18` (M6 `t8152` dual-ASC `ascwrap-v8` post-office)

`g7_agx_soc_lookup(chip_id, board_id)` resolves an exact `(chip_id, board_id)`
entry (or unpinned `board_id == 0` wildcard for extracted-only SoCs) and
returns `NULL` on unknown chips or mismatched pinned boards.
`g7_agx_soc_validate_resources()` enforces:

1. Valid `agxw_profile_lookup(soc->agxw_profile_id)` and `(chip_id, board_id)`
   identity match.
2. Exact 16-KiB-aligned `sgx_mmio`, `asc_mmio`, and (when dual-ASC) `asc1`
   windows matching the SoC descriptor.
3. All seven carveout regions (`handoff`, `ttbs`, `pagetables`, `shared_l2`,
   `gfx_text`, `gfx_data`, `gfx_shared_ro`) 16-KiB-aligned inside
   `[soc->dram_base, soc->phys_limit)`, meeting backend minimum sizes (exact
   text/data/shared-RO sizes on `G7_AGX_QUAL_QUALIFIED` boards), with host CPU
   pointers strictly `NULL` on `__DATA` and `__SHARED_RO`.
4. Pairwise disjointness across all MMIO and carveout intervals plus optional
   UEFI/OS RAM disjointness via `ram_overlap`.

[G7AgxHost.inc](../firmware/agx/host/G7AgxHost.inc) mirrors the 15-SoC table
inline for EDK2 (`G7AgxDramBase`, `G7AgxPhysLimit`, `AscSize`, `GfxNubPath`)
without adding external header dependencies, while
[firmware/agx/compose.py](../firmware/agx/compose.py) validates
`targets/boards/<target>.json` and fails closed when attempting to compose live
AGX overlays for any non-`"qualified"` board.

### Target-Aware Overlay Preparation (`firmware/prepare.py --target <board>`)

[firmware/prepare.py](../firmware/prepare.py),
[tools/lab/session.py](../tools/lab/session.py), and
[tools/lab/receipt.py](../tools/lab/receipt.py) accept `--target <slug>`
(defaulting to `j516c`):

```sh
umask 077
python3 -B firmware/prepare.py \
  --mu "$MU" \
  --target <slug> \
  --out "$LAB/composed"
```

When loading `targets/boards/<slug>.json`, `prepare.py`:

- **Adapts CPU & SMP counts**: Derives allowed `--cpus` worker counts and
  P-core admission bounds (`MIN(<p_cores>u, GXP_NCPU)`) from the profile's
  `cpu.count` / `p_cores` / `clusters` instead of assuming J516c's 12 P + 4 E
  layout.
- **Gates the `0x400000000` MMIO guard quirk**: Applies `j516c-mmio.patch`
  **only** when explicitly declared in `mmio_guard_quirks` and raises
  `ValueError` if a board has live MMIO or `disp0` at `0x400000000` (including
  `0x6040` / `0x6041`).
- **Gates DockChannel trackpad reset**: Applies `j516c-trackpad.patch` only on
  `dockchannel-mtp` targets (omitted on M1 `spi-hid`, M6 `iop-mtp`, and
  headless/desktop targets).
- **Propagates boot/xfer/thermal metadata**: Supplies `boot`, `xfer.doorbell`,
  `reserved_memory`, `expected_fan_mask`, and `(chip_id, board_id)` to
  `session.py` and `receipt.py` while keeping all five Project Mu ANS defines
  strictly `FALSE` for volatile sessions.

---

## 5. 4-Tier Staged Qualification Workflow

New Apple Silicon boards progress strictly through four fail-closed tiers. No
board may skip a tier or claim `qualified` without reproducible bare-metal
receipts.

| Tier | State | Gate & Required Verification |
|---|---|---|
| **Tier 0** | `unverified` (offline) | Generate `targets/boards/<slug>.json` via `adt_extract.py` (preferring a `live/` dump); pass `preflight.py` (all safety invariants, 0 failures); pass host E2E verifiers (`verify_boardgen.py`, AGX contract tests, QEMU NT 6.0–6.3 driver checks). Zero live hardware access. |
| **Tier 1** | `experimental` (single-CPU volatile) | Confirm live `(chip_id, board_id)` from real hardware ADT; add `GXP_QUAL_EXPERIMENTAL` entry in `include/gxp_boards_gen.inc`; build volatile firmware via `firmware/prepare.py --target <slug>` (all 5 ANS flags `FALSE`, explicit `GXP_FLAG_BRINGUP_OPTIN`). Run single-CPU volatile boot under `tools/lab/guard.py` + `G7DIAG.EXE /com1` + `G7REPORT.EXE`; verify `receipt.py` confirms live identity, dynamic SMC mask, clean thermal/fan release, and Ctrl-] exit. |
| **Tier 2** | `experimental` (SMP / HW-MMU / WDDM / AGX) | Enable `--smp-jit --cpus <N>` with EL1 shadow paging (`--hw-mmu`); verify all N logical CPUs (`G7WORK.EXE` / `G7DIAG.EXE`), dynamic DISPI/CVT-RB WDDM (`G7W11.SYS`, `G7OGL.DLL`), input (`spi-hid` / `dockchannel-mtp` / `iop-mtp`), and target-specific AGX validation (`g7_agx_soc_validate_resources()` + matching shader chip/ISA manifest). Keep speaker `amp_hw_unmute = false` until a hardware-verified thermal-lease safety profile exists. |
| **Tier 3** | `qualified` | Archive reproducible hardware receipts across Tier 1 and Tier 2 on real hardware; promote `targets/boards/<slug>.json` (`"qualification": "qualified"` with `adt_source.kind == "live"` and `board_id_verified == true`), `include/gxp_boards_gen.inc` (`GXP_QUAL_QUALIFIED`), and `g7_agx_soc_contract.c` / `G7AgxHost.inc` (`G7_AGX_QUAL_QUALIFIED`) so `fw_flags == 0` admits by default. |

---

## 6. Unified Bring-Up Doctor (`G7DIAG.EXE`)

[G7DIAG.EXE](../tools/bringup/README.md) is the single freestanding PE32+
(`-nostdlib`, `console:6.0`) bring-up verifier shared across Vista SP2, Windows
7 SP1, and Windows 8.1 Update x64 on all M1–M6 targets:

```sh
make bringup-x64   # builds build/x64/G7DIAG.EXE
```

Run inside the guest:

```cmd
G7DIAG.EXE /com1
```

Each probe flushes immediately to `stdout` (and mirrors bounded lines to
`\\.\COM1` with a 2-second write timeout when `/com1` is passed) so early
diagnostics survive even if a later experimental driver stalls:

1. `[G7DIAG] os` — True NT version/build/SP/product/arch (`RtlGetVersion`),
   WOW64 bit, and `MiniNT` vs `GetShellWindow()` (`winpe`, `desktop`,
   `no_shell`, `inconclusive`).
2. `[G7DIAG] cpu` — Logical CPU count and per-CPU `SetThreadAffinityMask`
   verification (up to 64 CPUs, restoring original affinity).
3. `[G7DIAG] bridge` — Read-only `\\.\Glass7` `GXP_IOCTL_INFO` +
   `GXP_IOCTL_BOARD_CAPS` (slug, qualification, fan count, GPU gen, board caps,
   bring-up opt-in flag).
4. `[G7DIAG] smc` — Live `G9SM` sample validated against the dynamic
   board-expected mask (`B_SOC`, optional battery, 0/1/2 fans).
5. `[G7DIAG] trackpad` — Read-only `G9TP` snapshot (`na` on desktops without
   `GXP_BOARD_CAP_TRACKPAD`).
6. `[G7DIAG] pci` — Present PCI device count and non-zero Configuration Manager
   problem codes by `Bus:Device.Function` only.
7. `[G7DIAG] display` — Live `EnumDisplaySettingsA` mode, dynamic WDDM
   `D3DKMT` version, and dynamic `dwmapi.dll` composition state.
8. `[G7DIAG] audio` — Dynamic `winmm.dll` `waveOut` count and `HDAUDIO` codec
   problem count.
9. `[G7DIAG] net` — Dynamic `iphlpapi.dll` adapter count, link-UP count, and
   non-APIPA readiness count (zero IPs, MACs, GUIDs, or SSIDs emitted).
10. `[G7DIAG] summary ok=O warn=W fail=F` — Exit code `0` (`fail=0`), `1`
    (`fail>0`), or `2` (usage error).
