<div align="center">

<img src="docs/assets/glass7-aero.png" alt="Aurora's four waving glass panes in amber, coral, violet and blue" width="112" />

# Glass7

**Windows Vista SP2, Windows 7 SP1 and Windows 8.1 Update x64 on Apple silicon** · [Aurora Silicon](https://github.com/aurora-silicon)

[![Branch unified-windows](https://img.shields.io/badge/branch-unified--windows-2ea44f.svg)](https://github.com/aurora-silicon/Glass7/tree/unified-windows)
[![NT 6 x64](https://img.shields.io/badge/NT%206-x64-1767ae.svg)](#on-device-boot-results)
[![Lab target J516c](https://img.shields.io/badge/lab-J516c%20M3%20Max-555a79.svg)](docs/j516c.md)
[![Status experimental](https://img.shields.io/badge/status-experimental-e3951c.svg)](docs/hardware.md)

[Build](#build) · [Boot results](#on-device-boot-results) · [Graphics](#graphics-on-j516c) · [Lab guide](docs/j516c.md) · [Hardware results](docs/hardware.md) · [Contributing](AGENTS.md)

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

The [WDDM 1.1 trial](drivers/graphics/wddm/) runs a Glass7 display
miniport and Direct3D 9/9Ex user-mode driver on Aurora's virtual VGA
adapter. It requires the opt-in IRQ profile and a disposable Windows 7
SP1 x64 image. Use
`make wddm-x64` with the WDK and SDK to build the package and probes.

The [combined J516c trial](firmware/agx/TRIANGLE.md#combined-ram-profile)
can run opaque triangle batches and desktop conversion on the G15C in
one Windows session. Firmware switches GPU address spaces after the
previous job completes. Windows still uses software vertex processing,
texture sampling and depth/stencil tests. The CPU applies coverage to
the guest surface and copies the converted image to the panel.
The [Mesa shader compiler](tools/agx-shaders/) runs offline. Check
[live DWM composition](drivers/graphics/wddm/AERO_NOTES.md) separately.

## Build

Use GNU Make, Python 3.12 and MinGW-w64. The desktop target needs the x86-64 cross compiler. The inventory target also uses the i686 compiler.

```sh
make desktop-x64
make drivers-x64
make all
```

- [G7.SYS and G7CTL](drivers/bridge/) check the live board identity and expose bounded operations through `\\.\Glass7`.
- [G7SMC](drivers/smc/) reports charge, temperatures, fan readings and input availability. The physical SMC and firmware retain control of cooling.
- [G7WORK](tools/g7work.md) runs a calculation on each Windows processor and checks an off-screen GDI bitmap. [G7GFX](drivers/graphics/) can temporarily switch display modes, verify five points on its test window and restore the original mode. These checks use the Windows display driver. They do not establish Apple GPU acceleration.
- [G7WIFI](drivers/wifi/) provides a network picker and separate scan and lease diagnostics. [G7NET](drivers/network/) targets the PCnet interface presented by the firmware. The built-in radio remains on the Mac side.
- [G7PNP](tools/g7pnp.c) inventories present PCI devices on x86 or x64. The x86 executable is for diagnostics only.

Use [test signing](tools/sign/) only in disposable test guests. Keep installation media, firmware blobs, signing material, credentials, disk images and raw machine logs private. The [staging tool](tools/stage/) operates on a new image without mounting the source. Start offline. Joining a network requires a separate radio-enabled build and explicit permission.

Related projects include [Glass9x](https://github.com/aurora-silicon/Glass9x) for Windows 95, 98 SE and Me and [GlassXP](https://github.com/aurora-silicon/GlassXP) for Windows 2000 and XP.
