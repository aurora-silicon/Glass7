<div align="center">

<img src="docs/assets/glass7-aero.png" alt="Aurora's four waving glass panes in amber, coral, violet and blue" width="112" />

# Glass7

**Windows Vista SP2, Windows 7 SP1 and Windows 8.1 Update x64 on Apple silicon** · [Aurora Silicon](https://github.com/aurora-silicon)

[![Branch unified-windows](https://img.shields.io/badge/branch-unified--windows-2ea44f.svg)](https://github.com/aurora-silicon/Glass7/tree/unified-windows)
[![NT 6 x64](https://img.shields.io/badge/NT%206-x64-1767ae.svg)](#on-device-boot-results)
[![Lab target J516c](https://img.shields.io/badge/lab-J516c%20M3%20Max-555a79.svg)](docs/j516c.md)
[![Status experimental](https://img.shields.io/badge/status-experimental-e3951c.svg)](docs/hardware.md)

[Build](#build) · [Boot results](#on-device-boot-results) · [Graphics](#graphics-on-j516c) · [Lab guide](docs/j516c.md) · [Multi-Mac bring-up](docs/multi-mac-bringup.md) · [Bring-up doctor (`G7DIAG`)](tools/bringup/README.md) · [ADT boardgen](tools/boardgen/README.md) · [Hardware results](docs/hardware.md) · [Contributing](AGENTS.md)

</div>

Glass7 shares one driver stack across all three editions. The first test machine is the **16-inch MacBook Pro with M3 Max (J516c)**. Use disposable test disks and keep the Mac's physical storage inaccessible to the guest.

[Aura](https://github.com/aurora-silicon/aura) and [Mu](https://github.com/aurora-silicon/mu) run on the Mac. AuroraCsm translates the Windows guest's x86-64 instructions and presents a BIOS PC with ACPI, PIIX3 IDE, VGA and PS/2 input. Glass7 uses a small Windows driver to reach the firmware services for the actual board. No other Glass checkout is required.

The supported editions are listed below. Windows 8.0 results in the lab record are historical.

## On-device boot results

| x64 media | Windows build | PE with Wi-Fi and DHCP | Installed shell and driver, offline | Installed shell, driver and DHCP |
| --- | --- | --- | --- | --- |
| [Vista SP2](https://archive.org/details/en_windows_vista_sp2_x64_dvd_342267_201906) | 6.0.6002 | Passed | Passed | Passed |
| [7 SP1](https://archive.org/details/en_windows_7_professional_with_sp1_x64_dvd_u_676939_201906) | 6.1.7601 | Passed | Passed | Passed |
| [8.1 Update](https://archive.org/details/en_windows_8.1_with_update_x64_dvd_6051480) | 6.3.9600 | Passed | Passed | Passed |

On the J516c, AuroraCsm ran each edition with one translated CPU and 2 GiB of guest RAM. The test-signed Glass7 driver reads battery, temperature and fan data from the Mac and checks the firmware trackpad record. The desktop check requires a running shell outside Windows PE and a live driver response.

The built-in radio joined before Windows started. Firmware exposed an Ethernet interface to the Windows inbox driver and allowed DHCP traffic only. Windows 7 and 8.1 each confirmed a lease on the first guest check during the follow-up runs. The separate Glass7 G7NET miniport has now obtained a lease in PE on each supported version.

Early runs exposed fan spin-up timing failures and CPU access faults. The [hardware results](docs/hardware.md) distinguish the original failures from retests with the updated firmware. See the [lab guide](docs/j516c.md) for the test conditions and disk checks.

The default is one translated CPU. On a powered J516c, Windows 7 SP1 x64
reached the desktop and verified work on all 16 M3 Max cores with the
experimental [offline SMP translator](docs/j516c.md#processor-and-display-checks).
The two-CPU translator reached the shell sooner on the same disk image.
The 16-core profile uses [Arm shadow paging](docs/hardware.md#windows-7-shadow-paging-on-16-cores-31-december-2026)
by default. Use `--no-hw-mmu` for a software control. A firmware timer
issue affected serial exit and cooling delays in the initial hardware MMU
runs, so those timings cannot establish the speedup from shadow paging.

The [standalone J516c profile](firmware/nvme/standalone.md) starts
Glass7 once from Arch and keeps guest changes on the Mac's SSD. The original
[read-only NVMe profile](firmware/nvme/) still uses the USB launcher and
discards changes on exit.

With the [paired Aura and Mu input changes](docs/j516c.md#built-in-keyboard-and-trackpad),
the J516c's built-in keyboard and trackpad passed a
[Windows 7 desktop check](docs/hardware.md#windows-7-built-in-input-on-j516c-31-december-2026)
for Space press and release, pointer movement, left click and dragging.
A [second check on NVMe](docs/hardware.md#windows-7-nvme-and-two-finger-scrolling-on-j516c-31-december-2026)
verified two-finger vertical scrolling in both directions.

## Graphics on J516c

On each supported Windows desktop, the display check switched to 1280×1024
at 32 bits per pixel, verified five points on its own window and restored
the previous mode without changing the registry. A separate GDI check
verified 4,096 pixels in memory.

The [offline AGX test](firmware/agx/) ran on the M3 Max before guest
startup. Two color passes and three depth passes matched the expected
128×128 images. The GPU powered down before the disk test started.
Windows used its inbox display driver in that test. Direct3D and OpenGL
in Windows cannot submit work through it.

The [Windows 7 driver](drivers/graphics/vbe/qualification.md) passed a
[16-CPU J516c test](docs/hardware.md#windows-7-xddm-display-on-j516c-31-december-2026)
at 1280×800, 1728×1117 and 1920×1080. It pairs a VideoPort miniport
with a GDI display DLL for CPU drawing on the virtual VGA adapter.
Build it with `make vbe-x64` for a disposable x64 SP1 desktop.
The normal desktop bundle keeps the inbox driver. The
[J516c installation](docs/hardware.md#installed-xddm-and-g15c-trials-on-j516c-31-december-2026)
uses a guest-only test certificate and saves 1728×1117 across boots.

The [Windows 7 presenter](firmware/agx/present/) runs
G15C compute while the 16-CPU guest is live. Firmware snapshots the
guest framebuffer, scales changed bands and converts them to 30-bit
color on the GPU, then copies the checked result to the built-in panel.
Qualify it on a [disposable disk with XDDM](firmware/agx/present/#repeating-the-combined-xddm-and-g15c-test)
before enabling [installed GPU presentation](firmware/nvme/standalone.md#installed-g15c-presentation).
[Paired USB maintenance](tools/console/README.md#installed-usb-maintenance)
is a separate opt-in for Windows diagnostics and signed display updates.
The standalone XDDM driver has no guest GPU interface.

The [Windows 7 graphics lab](tools/aero/) has two separate configurations.
The standalone guest can run an x64 application with software Direct3D.
On an Apple Silicon Mac running macOS, a separate Windows disk can use
a VMware SVGA 3D adapter for hardware-backed Direct3D 9Ex and Aero Glass.
Build the guest checks with `make aero-x64`. Neither configuration changes
the installed Glass7 display package.

The unified NT 6.0–6.3 [WDDM 1.1 driver](drivers/graphics/wddm/)
(`g7w11.sys` + `g7umd.dll`) runs on Aurora's virtual VGA adapter with the
opt-in IRQ profile and disposable media across Windows Vista SP2 (6002),
Windows 7 SP1 (7601) and Windows 8.1 Update (9600) x64. It dynamically
adopts live DISPI/CVT-RB panel modes, enforces a 3-primary Segment 1 VRAM
budget on Windows 8.1, supports live Aero Glass and DWM composition, and
offloads 2D Blt/Quad/Blur8 operations through Accel2D. Build the package
and probes with `make wddm-x64` using the WDK and SDK.

Qualification results are tracked strictly by execution environment in
[hardware results](docs/hardware.md#qualification-campaign-1-january-2027):

- **Bare-metal J516c**: Windows 7 SP1 x64 (`board70`) passed on 16 M3 Max
  cores with NEON SSE/SSE2/SSE3 JIT, G15C Accel2D Blt/Quad/Blur8 and
  combined SM2 TA+FS (`12,301.40 MB/s` `winsat dwm`, 4,798 batches /
  37,375 ops / 0 faults, 137/137 G15C draws, 720 desktop frames). A
  follow-up `board71` build adding [Zero-Copy G15C scanout](firmware/agx/present/ZEROCOPY_SCANOUT_FAILURE_MODES.md),
  the [SSE4.1/4.2/POPCNT ARM64 JIT](firmware/JIT_SSE4_OPT_FAILURE_MODES.md)
  and multi-SoC AGX support is built and offline-qualified awaiting a local
  bare-metal Arch SSH session.
- **16-vCPU Aurora Metal CSM**: Passed across Vista SP2 (after fixing the
  `JitShouldBreakForIrq` SMP AP IRQ-delivery race), Windows 7 SP1
  (`csm-full-sse4` and `csm-base`) and Windows 8.1 Update (`csm-full` at
  1280×1024×32@60) with [Render3D v2](firmware/agx/render/RENDER3D_V2_FAILURE_MODES.md)
  (`G73D` Metal/AGX pipeline), Accel2D, and live DWM composition. On
  Windows 7 Aurora Metal CSM, the opt-in [Direct3D 10/11 FL 10_1 UMD](drivers/graphics/d3d10/D3D10_11_FAILURE_MODES.md)
  (`g7umd10.dll`, native DXGI present via `G7D11 --hardware`) and
  [OpenGL 2.1 ICD](drivers/graphics/opengl/OPENGL_ICD_FAILURE_MODES.md)
  (`g7ogl.dll` + [G7OGLCHECK.EXE](tools/opengl/G7OGLCHECK_FAILURE_MODES.md))
  also passed live checks.
- **QEMU TCG**: Verified unified WDDM 1.1 installation and live composition
  on Vista SP2 (`--ps20 --aero`, `--with-d3d10-ogl`, `G7GLASS verified=1`)
  and Windows 8.1 Update (`1280×1024×32@60`).

The [combined J516c trial](firmware/agx/TRIANGLE.md#combined-ram-profile)
documents the earlier bounded triangle-plus-desktop G15C profile. The
[Mesa shader compiler](tools/agx-shaders/) runs offline. Check
[live DWM composition](drivers/graphics/wddm/AERO_NOTES.md) for composition
diagnostics and known environment-specific notes.

## Build

Use GNU Make, Python 3.12 and MinGW-w64. The desktop target needs the x86-64 cross compiler. The inventory target also uses the i686 compiler. WDK/SDK targets (`wddm-x64`, `d3d10-x64`, `opengl-x64`) also use Clang and `lld-link` with `KITS` set to a local WDK/SDK root.

```sh
make desktop-x64
make drivers-x64
make all

# Opt-in bring-up, audio, networking and OpenGL diagnostic targets (MinGW-w64)
make bringup-x64 audio-x64 netcheck-x64 oglcheck-x64

# Opt-in Direct3D 10/11 UMD and OpenGL 2.1 ICD (requires Clang, lld-link and KITS)
make d3d10-x64 opengl-x64 KITS="$KITS"
```

- [G7.SYS and G7CTL](drivers/bridge/) check the live board identity through fail-closed M1–M6 admission ([include/gxp_boards.h](include/gxp_boards.h), [include/gxp_boards_gen.inc](include/gxp_boards_gen.inc)) and expose bounded operations through `\\.\Glass7`.
- [G7SMC](drivers/smc/) and [G7POWER_WMI.EXE](drivers/smc/g7power_wmi.c) report charge, temperatures, dynamic 0/1/2-fan readings, panel/backlight WMI state and input availability. The physical SMC and firmware retain control of cooling.
- [G7DIAG.EXE](tools/bringup/README.md) (`make bringup-x64`) is the unified NT 6.0–6.3 bring-up doctor across M1–M6 targets; [ADT boardgen](tools/boardgen/README.md) and [targets/boards/](targets/boards/README.md) drive offline board extraction and safety preflight ([Multi-Mac bring-up](docs/multi-mac-bringup.md)).
- [G7WORK](tools/g7work.md) runs a calculation on each Windows processor and checks an off-screen GDI bitmap. [G7GFX](drivers/graphics/) switches display modes, verifies five points on its test window and restores the original mode.
- [G7AUDIO.EXE](tools/audio/g7audio.c) (`make audio-x64`, [HDA audio](firmware/audio/AUDIO_FAILURE_MODES.md)) tests 48 kHz WASAPI/WaveOut playback and HDA codec state (verified in Aurora Metal CSM; hardware speaker unmuting remains fail-closed).
- [G7WIFI](drivers/wifi/) provides a network picker and separate scan and lease diagnostics. [G7NET](drivers/network/) targets the PCnet interface presented by the firmware, and [G7NETCHECK.EXE](tools/netpackage/g7netcheck.c) (`make netcheck-x64`, [full networking bridge](firmware/radio/FULL_NET_FAILURE_MODES.md)) verifies ARP, ICMP, DNS, HTTP and 64 KiB TCP echo in Aurora Metal CSM. The built-in radio remains on the Mac side.
- [G7OGLCHECK.EXE](tools/opengl/g7oglcheck.c) (`make oglcheck-x64`) verifies live [OpenGL 2.1 ICD](drivers/graphics/opengl/OPENGL_ICD_FAILURE_MODES.md) (`g7ogl.dll`) rendering, RGBA and depth readback alongside the opt-in [D3D10/11 FL 10_1 UMD](drivers/graphics/d3d10/D3D10_11_FAILURE_MODES.md) (`g7umd10.dll`).
- [G7PNP](tools/g7pnp.c) inventories present PCI devices on x86 or x64. The x86 executable is for diagnostics only.
- Firmware overlays include the opt-in [SSE4.1/4.2/POPCNT ARM64 JIT](firmware/jit-sse4-opt.patch) and the [NEON JIT + SMP AP IRQ delivery fix](firmware/jit-sse-neon.patch).

Use [test signing](tools/sign/) only in disposable test guests. Keep installation media, firmware blobs, signing material, credentials, disk images and raw machine logs private. The [staging tool](tools/stage/) operates on a new image without mounting the source. Start offline. Joining a network requires a separate radio-enabled build and explicit permission.

Related projects include [Glass9x](https://github.com/aurora-silicon/Glass9x) for Windows 95, 98 SE and Me and [GlassXP](https://github.com/aurora-silicon/GlassXP) for Windows 2000 and XP.
