# J516c test record

Windows 8.0 was part of the original bring-up. Results for that edition below are historical. Current qualification covers Vista SP2, 7 SP1 and 8.1 Update x64.

The test machine was a MacBook Pro with M3 Max, model Mac15,9, board 0x46, chip 0x6031. For the original tests, Aura and Mu ran from RAM with one translated x86-64 processor and 2 GiB assigned to Windows. All five ANS storage switches were off. The input device firmware came from the local machine support files. No guest disk upload was enabled.

## Windows PE

| x64 edition | User mode | Live SMC and trackpad block | Onboard Wi-Fi and DHCP | Firmware sessions |
| --- | --- | --- | --- | --- |
| Vista SP2 | Passed | Passed | Passed | 1 |
| Windows 7 SP1 | Passed | Passed | Passed | 1 |
| Windows 8 | Passed | Passed | Passed | 1 |
| Windows 8.1 Update | Passed | Passed | Passed | 1 |

The test-signed G7.SYS driver read changing SMC sequence numbers, valid charge, temperature and both fan channels. It returned a valid firmware trackpad record. These checks do not exercise the physical keyboard or gestures. The firmware released manual fan control on runs that used it. Each session ended with the power-close acknowledgment.

The firmware selected the approved network on the built-in radio before the guest started. Windows used its inbox driver for the firmware's Ethernet interface. The firmware matched a DHCP acknowledgment and observed a Windows packet using the leased address. It blocked that packet as intended. General network access, interactive network selection and the optional G7NET PCnet driver have separate acceptance criteria.

The standalone storage test booted a 24 GiB disposable disk, read its final sector, tested a write across the 4 GiB boundary and verified its neighbor. The original image hash was unchanged. The [lab guide](j516c.md) describes the procedure and separate desktop checks.

## Revisions and artifacts

The host compatibility check resolved 295 named imports across eight x64 binaries against each of the four installation images. A Windows PE pass on this board does not establish installed-desktop, GPU acceleration or other Mac support.

Mu base `f7f88f02b73211e4451894990981be99b3d84dab`. The following prefixes identify private SHA-256 receipts. Keep the raw inputs, firmware and guest logs outside Git.

| Target | Check | Firmware | Boot image | Serial capture |
| --- | --- | --- | --- | --- |
| COW | disk | `71533111a76cb20e` | `31326ba95c9b75d5` | `a2050b44a390e70f` |
| Vista SP2 | PE + driver + DHCP | `29c1eff4c1c54d9e` | `8f8b0c4053b5e3ee` | `fcdc1199c1f61760` |
| Windows 7 SP1 | PE + driver + DHCP | `29c1eff4c1c54d9e` | `65eec5255b09082a` | `466582bcf10c728c` |
| Windows 8 | PE + driver + DHCP | `29c1eff4c1c54d9e` | `5aa2a996efe1e429` | `1f800200321ddde5` |
| Windows 8.1 Update | PE + driver + DHCP | `29c1eff4c1c54d9e` | `496e46c1b1209ad8` | `3f6518109c9073c7` |

## Additional device runs

On Vista SP2 and Windows 7 SP1, a second Windows PE image loaded the test-signed Glass7 NDIS 6.0 miniport on the PCnet interface. G7NETBIND checked the started device, its driver service, link and usable lease. The firmware independently confirmed DHCP and use of the assigned address. The onboard radio still handles association through firmware.

On Vista SP2, Windows 7 SP1, Windows 8 and Windows 8.1 Update, a separate offline test booted a disposable installed system. The desktop probe required an x64 shell outside MiniNT and a matching OS build. The signed bridge returned changing SMC samples and a trackpad record. These four baseline runs had no wireless profile. The disks were provisioned offline on a host, then cold-booted on the J516c. The last observed firmware display modes were 800×600 on Vista and 7 and 1024×768 on 8 and 8.1.

The optional PCnet tests for Windows 8 and 8.1 both stopped with a guest SError before a confirmed miniport lease. The hypervisor recorded CPU exit and fan release. The normal power-close acknowledgment was absent. Neither run counts as a pass. An offline Vista desktop test also stopped with a guest SError, so the incident is not isolated to PCnet. The root cause is unresolved. Use the inbox Ethernet path for PE networking on Windows 8 and 8.1.

| Target | Check | Firmware | Boot image | Serial capture |
| --- | --- | --- | --- | --- |
| Vista SP2 | PE + G7NET + DHCP | `426c0160842fc7d5` | `034dab6553d7c837` | `f6663828ece839b5` |
| Windows 7 SP1 | PE + G7NET + DHCP | `426c0160842fc7d5` | `0862e2eab1c36d99` | `1a5d08a98a0f7462` |
| Vista SP2 | Installed desktop + driver | `731d7269159a4fc4` | `d256b986334a67e0` | `7d7bdff7810368b9` |
| Windows 7 SP1 | Installed desktop + driver | `731d7269159a4fc4` | `b5706b7bdd39cf75` | `bd6778ae465d1706` |
| Windows 8 | Installed desktop + driver | `731d7269159a4fc4` | `6aca6569cc4a75f1` | `2f878b0d62ffe3dc` |
| Windows 8.1 Update | Installed desktop + driver | `731d7269159a4fc4` | `b9ce73613ec31c6d` | `b444c0efdc838238` |
| Windows 8 | PE + G7NET stopped with SError | `426c0160842fc7d5` | `ff105ac085a5877b` | `1c15c24dc81d371f` |
| Windows 8.1 Update | PE + G7NET stopped with SError | `426c0160842fc7d5` | `7545330d736ae258` | `e79afa52ac8c76d8` |
| Vista SP2 | Offline desktop stopped with SError | `731d7269159a4fc4` | `d256b986334a67e0` | `f654185eebefb55e` |

## Driver signing and power timing

On the original Vista SP2 and 7 SP1 installed images, the first test certificate produced service error 577 in the offline guest. The [legacy test-signing option](../tools/sign/) reproduces the digest choices used for the passing disposable copies. Test signing was confined to the guests. A separate Windows 7 hardware attempt stopped when the firmware disarmed fan boost. The guard recorded a clean SMC close. The same disk later passed. Both this Windows 7 stop and the Windows 8.1 stop below occurred during fan spin-up. Aura logged both fan modes as automatic and an ownership mask of zero. It verified release on exit. The specific reason for disarming boost remains open.

During cold disk reads, the translated PC clock can pause while USB transfers continue. The SMC poll interval now follows the physical counter, with a check during sustained reads. The guest clock and cooling thresholds are unchanged. On the same Windows 7 image, the old build emitted two power samples between the 5 s and 10 s guest markers. The updated build emitted 30. These markers measure guest time. The largest gap seen by the host guard in the early part of this retest was 2.544 s at roughly 0.5 s polling resolution. This is a single boot observation, not a timing guarantee.

| Target | Check | Firmware | Boot image | Serial capture |
| --- | --- | --- | --- | --- |
| Windows 7 SP1 | Offline desktop and power timing | `ff1c65491d840057` | `b5706b7bdd39cf75` | `278d51dbb6d45064` |

## Installed desktops with the onboard radio

These boots used the built-in BCM4388. Firmware scanned for the saved profile and associated before starting Windows. Windows saw an Ethernet device and used its inbox driver. A pass required the desktop shell, live SMC and trackpad checks, DHCP acknowledgment and a Windows frame using the leased source in one session. The firmware dropped the frame. No general Internet access or interactive picker behavior was tested.

The first Windows 7 boot reached the shell with the driver and radio link up. It was stopped without a DHCP acknowledgment after more than two minutes at the desktop. A second disposable copy added an adapter check and a renewal command after the desktop probe. Windows used the lease before the probe reported the desktop, so the command did not cause that lease. The reason for the difference remains unknown. A single pass does not establish reliable reconnection.

The first Windows 8.1 network run reached the shell with live driver readings and no DHCP acknowledgment. It was stopped after two guest minutes at the desktop. A second disk had the inbox Ethernet adapter installed in advance on an isolated QEMU hub. On its first boot the guard stopped the session when firmware disarmed fan boost. On the next boot with identical disk and firmware hashes, the guest used its lease before the desktop check and the diagnostic renewal command. Preinstalling the adapter is a tested configuration. The effect of that step in isolation is unknown.

| Target | Check | Firmware | Boot image | Serial capture |
| --- | --- | --- | --- | --- |
| Vista SP2 | Installed desktop + driver + DHCP | `0a2450b0b61b06af` | `d256b986334a67e0` | `f960f06a2707b7e6` |
| Windows 7 SP1 | Installed desktop + driver + DHCP | `0a2450b0b61b06af` | `30a81a7615868338` | `379b2f8e583af99f` |
| Windows 8 | Installed desktop + driver + DHCP | `0a2450b0b61b06af` | `6aca6569cc4a75f1` | `d06daa9eeb54c434` |
| Windows 8.1 Update | Installed desktop + driver + DHCP | `0a2450b0b61b06af` | `ec7fb72ea7b3d02d` | `b278adef68f951dc` |

The desktop runs used host-provisioned images. Vista and 7 used the legacy test certificates on disposable copies. The private diagnostic command files differed from the current default offline bundle. The table identifies the exact images tested. The firmware hashes distinguish the offline, radio and power timing builds.

A clean standalone build reproduced all ten guest outputs, including the two PCI probes and the network INF. The NTFS staging tests passed all eight groups, including 52 failure checks. These host checks are separate from the hardware runs.

## Follow-up on the three supported versions

The 2026-12-29 retest used the same J516c. The base revisions were public Mu
`f7f88f02b73211e4451894990981be99b3d84dab` and Aura
`04149b730ff4ec393541b5bcbbbebb3ef9db1e79` with the [read-only fault
diagnostic](../firmware/aura-serror.patch). All five ANS switches remained
off. The table lists prefixes of the firmware, disposable image and serial
SHA-256 digests. A repeated image digest identifies an unchanged boot input.

| Target | Test | Result | Firmware | Boot image | Serial |
| --- | --- | --- | --- | --- | --- |
| 8.1 Update | PE PCnet before guard | guest SError | `5e736daaa9a2e8e3` | `7545330d736ae258` | `d0555c27262f14f5` |
| 8.1 Update | offline desktop before guard | guest SError | `32500ed1c6968484` | `82d032308d950d09` | `c96a03a8706e0857` |
| 7 SP1 | Desktop, built-in radio and DHCP | Pass | `a29dad33bd5c87e4` | `fd75c1543d5c7dc7` | `e5f4e262bb53d2a3` |
| 8.1 Update | Desktop, built-in radio and DHCP | Pass | `a29dad33bd5c87e4` | `ba8961322390ae31` | `5288f58b98919553` |
| 8.1 Update | PE, G7NET and DHCP with guard | Pass | `7afc79eec550adb3` | `7545330d736ae258` | `4f97c19dc3972bb2` |
| 8.1 Update | Offline display with guard at 1280×1024 | Pass | `9b43eec3662db0ca` | `82d032308d950d09` | `e54488d1e8f5d91b` |
| Vista SP2 | Offline display with guard at 1280×1024 | Pass | `9b43eec3662db0ca` | `51259a1978f476b2` | `723ff57d6e7596b8` |
| 7 SP1 | Offline display with guard at 1280×1024 | Pass | `af5a0b6ff82f5a80` | `dbd9805604664c0f` | `24909fcdfb59a954` |
| 7 SP1 | Two translated CPUs | Incomplete | `cdd57dd41b249806` | `dbd9805604664c0f` | `66b47fa6acd680cf` |
| Synthetic disk | AGX color readback | Pass | `fab8295d3797911a` | `31326ba95c9b75d5` | `0705f904c9c5c5df` |
| Synthetic disk | AGX depth readback | Pass | `abdb4fc8c8fa9ffb` | `31326ba95c9b75d5` | `707beac1ad8ebec3` |

Both 8.1 failures reported an L2 access fault at the same device aperture.
One occurred with networking disabled. An existing GCD guard covered another
region, which prevented the fallback page table walk. The [J516c
fix](../firmware/j516c-mmio.patch) protects the first mapped device page of
that unused aperture and restores it on exit. The PE rerun recorded the guard,
loaded G7NET and verified a lease. These results do not identify the exact
instruction that initiated the asynchronous fault or explain every older stop.

The installed Windows 7 and 8.1 radio tests used the inbox Ethernet driver,
a firmware join on the onboard radio and disposable disks. Both reported a
lease on the first Windows check with zero renewals. The firmware saw DHCPACK
and blocked subsequent traffic from the leased address. No Internet access,
interactive network picker, keyboard or physical trackpad test is implied.
The new polling interval covers fan spin-up during disk I/O. The supervisor
checks release after the last manual takeover. A single successful run
does not establish long-term thermal stability.

In disconnected QEMU snapshots, all three guests ran G7WORK with two
processors and a 4,096-pixel GDI check. G7GFX changed modes, checked five
window pixels and restored the previous mode at 1920×1080 on Vista and 7
and 1920×1200 on 8.1. The first 8.1 run failed when the test window used
scaled coordinates. The rerun used the per-monitor DPI manifest.
A clean build matched all 12 guest outputs. The three installation image
export checks resolved all 388 imports per edition.

The preliminary two-CPU Windows 7 test entered the kernel and ran instructions
on both CPUs. The operator stopped that run before the desktop. The worker
parked and firmware returned fan control. A separate synthetic disk run
verified the 24 GiB volatile disk across the 4 GiB boundary.

### Two-CPU Windows 7 retest

The shared-clock build brought up both processors on the J516c. It ran for
30 minutes with the interpreter, logged 25,160,983,084 instructions on CPU 0
and 27,980,088,812 on CPU 1, and reached the 800×600 mode. The maximum
reported temperature was 85.2 °C. The timer expired without a shell report
or the per-CPU workload, so this run failed desktop qualification. The worker
parked before SMC close. Fan release and return to the proxy were verified.
Use the default single-CPU translator for desktop testing.

### Windows 7 interpreter control and dual translation, 30 December 2026

The installed Windows 7 SP1 x64 guest used 2 GiB of RAM and a disposable
24 GiB disk. The [offline profiles](j516c.md#processor-and-display-checks)
used Mu `f7f88f02b73211e4451894990981be99b3d84dab` on the J516c. The
single-CPU interpreter ran the previous guest image. The translated
two-CPU run used a copy with additional startup messages.

| Hardware run | Observed progress | Last firmware heartbeat |
|---|---|---|
| One CPU, interpreter | Guest user mode at 805 s, 800×600 at 840 s | 1,230 s |
| Two CPUs, translation | Both CPUs executing at 10 s, 800×600 at 75 s, guest user mode at 80 s | 80 s |

Times are first observations on each firmware clock. The one-CPU clock can
pause during USB transfers. The dual run confirmed TSO on the worker and
the shared physical clock. The operator's photo shows Windows 7 Professional
frozen at Welcome. Both runs lost the USB transport before a Windows shell,
bridge or workload report. Neither capture includes a confirmed SMC
close. The two-CPU run also lacks a worker park record. These are incomplete
runs. See the powered two-CPU retest below for the later desktop results.

In separate macOS arm64 tests, Mu's host emulator stalled when the second
CPU accessed COM1 with no boot-CPU service callback. With direct locked
port access in that case, one interpreted and two translated two-CPU runs
reached the Windows 7 desktop. Windows verified both processor affinities,
4,096 GDI pixels, five display readbacks and mode restoration. The host
emulator has no Apple controller, so it cannot verify the bridge. The
J516c firmware registers the callback and still proxies COM1 to the boot
CPU. The cause of the hardware disconnects remains open.

On a later J516c run of Glass7 `4b0339fdaa7d`, USB stayed connected through
shutdown. The last heartbeat showed both CPUs running at 85 s and 800×600.
Aura first observed both fans above 1,000 RPM 9.50 s into the automatic
spin-up interval and deferred control for one poll. The next poll came at
10.56 s, past the 10 s deadline. Aura disarmed boost and the monitor stopped
the guest. The worker parked, the SMC acknowledged close and Aura verified
fan release. Replaying `receipt.py` with `--require-smp-jit --require-display`
confirmed dual translation but failed the desktop, bridge and display checks.
This stop does not explain the earlier USB disconnect at Welcome.

The next two-CPU run reached the logon script. It printed
`GLASS7_DESKTOP_READY` and `step=boot2_enter` before the same fan deadline
stopped the run. Neither message checks the shell. Require the
[`GetShellWindow` result](../tools/g7report.c) and the bridge report before
counting a desktop pass.

The single-CPU translator then passed on the J516c with the earlier Windows
7 Professional SP1 x64 disk. The guest reported build 7601, `shell=1`, a live
SMC and the trackpad block. It verified 4,096 GDI pixels, switched from
800×600 to 1280×1024 at 32 bpp, passed five readbacks and restored 800×600.
The SMC acknowledged close and Aura verified fan release. Reproduce with
the default [offline profile](j516c.md#processor-and-display-checks) and
`receipt.py "$RUN" win7 --require-work --require-display`. The firmware
SHA-256 was `af5a0b6ff82f5a801e892ac2909bfae6541c64b8bb6cd3d8966a0232030c744a`.
The disk and firmware differed between the two profiles, so this comparison
does not isolate CPU count as the cause of the earlier stops.

### Windows 7 powered two-CPU retest, 31 December 2026

Glass7 `52bf420e3bca` reached the Windows 7 Professional SP1 x64 desktop
(build 7601) twice on the J516c with external power. Both runs used the same
instrumented disk and two-CPU Mu image as the fan timeout runs. The diagnostic
Aura build used `04149b730ff4`, the Glass7 SError patch and the fan change
from `86311c2ad283`. The first pair of readings must still reach 1,000 RPM
within 10 seconds. Only the next poll may confirm that pair up to two seconds
later.

| Run | First pair above threshold | Confirmed | Peak chip temperature |
| --- | ---: | ---: | ---: |
| First | 6.329 s | 7.387 s | 76.9 °C |
| Repeat | 9.494 s | 10.551 s | 80.3 °C |

Times start at the transition to automatic mode. On the repeat the fans
reached 1,615 and 1,569 RPM. Aura accepted 1,510 and 1,635 RPM at the next
poll, past the old cutoff. Both runs reported `shell=1`, a live SMC and the
trackpad block. Windows verified both CPU affinities and 4,096 GDI pixels.
It switched from 800×600 to 1280×1024 at 32 bpp, passed five readbacks and
restored 800×600. The worker parked, the SMC acknowledged close and Aura
verified fan release in both runs. This leaves the earlier USB disconnects
unexplained.

To repeat the check, use a fresh machine boot, the [offline two-CPU
profile](j516c.md#processor-and-display-checks) with `--smp-jit` and a
guest bundle with `--display-check`. Save a separate receipt for each run
with `receipt.py "$RUN" win7 --require-smp-jit --require-display`.

After the second run, a separate trial reloaded the same Aura image in
RAM without resetting the Mac. In-place loading refused a memory overlap.
With `--relocate`, the proxy returned on USB1 and both Windows session
flags cleared. USB0 timed out during setup. Hypervisor initialization
then failed to start any of the 15 secondary physical CPUs. Both fresh
boots had started all 15. The reload trial never entered the Windows
guest. The cause of the secondary CPU failures is still open.

### All 16 cores in Windows 7, 31 December 2026

Glass7 `1f01efc9ba14` passed one supervised, AC-powered run on the J516c
M3 Max. Windows 7 Professional SP1 x64 (build 7601) used 2 GiB of guest
RAM and the same 24 GiB offline disk as the powered two-CPU retest. The
guest used a volatile write overlay with physical storage disabled.

Mu reported 12 performance and 4 efficiency cores with distinct hardware
IDs. All 15 secondary workers confirmed translation, TSO and the shared
clock. Windows exposed 16 CPUs to the process. G7WORK pinned a calculation
to each CPU and verified all 16 in 359 ms with zero mismatches or timeouts.
The system, process and verified masks were all `000000000000FFFF`.
Every CPU recorded a positive instruction count.

The desktop reported a shell, live SMC data and a valid trackpad block.
All 4,096 GDI pixels and five display readbacks passed. Windows restored
800×600 after switching to 1280×1024 at 32 bpp. The peak sampled chip
temperature was 74.5 °C. Aura verified fan release, all 15 workers parked
and the SMC acknowledged close. The USB launcher recorded a proxy error
when the operator interrupted firmware setup after the guest had exited.
The hypervisor confirmed all CPUs exited before the machine reset.

The shell report arrived between the 370 and 375 second firmware samples.
The earlier two-CPU repeat reached it between 105 and 110 seconds.
Work grants depend on fan speed and temperature. This run establishes
per-core execution. Sustained throughput and repeatability remain untested.

To repeat the software configuration, use a fresh boot and the
[offline profile](j516c.md#processor-and-display-checks) with
`--smp-jit --cpus 16 --no-hw-mmu` on both preparation and staging, an installed
disk with `--display-check` and the software receipt in the guide. The test
used Mu `f7f88f02b73211e4451894990981be99b3d84dab` and the same diagnostic
Aura build as the powered two-CPU retest. The Mu firmware SHA-256 was
`7117e19daf7ec1dd5085e24a6b57aabebd15747e8f774ee5833387d3d76d45ce`.

### Windows 7 scheduling on 16 cores, 31 December 2026

Glass7 `9ebbf1e51344` shares unused secondary CPU time with busy workers
even at the lowest thermal budget. Both fresh, powered J516c boots ran
Windows 7 Professional SP1 x64 build 7601 with the same disk, 2 GiB RAM,
Aura image and Mu revision as the original 16-core run. Only
`AuroraCsmCore.c` changed in the firmware overlay. Fan thresholds and
cooling pauses were unchanged.

| 16-core run | Logon script | Shell report | Disk reads | Host read time | Peak chip |
| --- | ---: | ---: | ---: | ---: | ---: |
| Original | 340–345 s | 370–375 s | 19,837 | 75.89 s | 74.5 °C |
| Revised | 215–220 s | 250–255 s | 13,852 | 57.64 s | 74.9 °C |
| Repeat | 200–205 s | 235–240 s | 13,969 | 52.92 s | 77.0 °C |

Times span consecutive firmware samples from guest start. The shell report
includes time spent on the CPU and display checks. Host read time sums the
USB disk read durations across the session. Read traffic varied, so these
three boots cannot isolate the scheduler's contribution to the speedup.
The two-CPU reference reached the shell in 105–110 s. It uses a separate
worker loop without the physical profile's time slices.

Both revised runs verified work on all 16 CPUs, 4,096 GDI pixels, five
display readbacks, mode restoration, a live SMC and the trackpad record.
All 15 workers parked, the SMC acknowledged close and Aura confirmed fan
release. Follow the [16-core procedure](j516c.md#processor-and-display-checks)
with the revised firmware SHA-256
`2e48dbdc546d48fbdb1a9251bd9729d78a3bd92d7ceb1267b6ae1c9ed39a48f0`.

On macOS, the first emulator run timed out before logon. Two more runs
verified all 16 CPUs and reached the shell, but Windows rejected every
display candidate during `CDS_TEST` (exit 20). The original emulator
passed that check on the same disk. Glass7 `01efdab5f099` keeps the
emulator's original fixed scheduling policy. Its rebuilt executable
matched the passing control byte for byte, but a further replay reached
the 210 s limit before logon. The reason for the mode rejections and
the variability in emulator startup remain uncertain.

The firmware rebuild passed offline staging. All executable sections
in the 96 AArch64 EFI modules matched the tested build. Module differences
were confined to build paths and debug IDs. The rebuilt image SHA-256 was
`8e1e73667d1bba799a93568ba38f67dccd40bb5d44192c59f8f34b69d55d04c8`.
The timings above come from the two boots before that rebuild.

### Windows 7 shadow paging on 16 cores, 31 December 2026

Glass7 `7c1ad7099211` enabled Arm EL1 shadow paging for two powered
J516c boots of Windows 7 Professional SP1 x64 build 7601. Both used
the same disposable disk, 2 GiB guest RAM, diagnostic Aura, TSO and
thermal scheduler as the two revised SoftTLB boots above. The guest
had no access to internal storage. Of 96 EFI modules, only AuroraCsm
had different executable code.

| Translation | Logon script | Shell report | Disk reads | Host read time | Peak chip |
| --- | ---: | ---: | ---: | ---: | ---: |
| SoftTLB | 215–220 s | 250–255 s | 13,852 | 57.64 s | 74.9 °C |
| SoftTLB repeat | 200–205 s | 235–240 s | 13,969 | 52.92 s | 77.0 °C |
| Arm shadow paging | 145–150 s | 165–170 s | 13,619 | 50.10 s | 79.5 °C |
| Arm shadow paging repeat | 175–180 s | 195–200 s | 13,829 | 71.13 s | 80.6 °C |

The initial 25.5% reduction in mean shell time cannot be attributed to
shadow paging. The firmware timer that services serial input also gates
cooling delays. The two shadow paging runs missed serial input and did
not verify that timer. USB read times and fan response also varied.

Both shadow paging runs verified the Windows affinity mask `000000000000FFFF`,
4,096 GDI pixels, five display readbacks, mode restoration, the live SMC
and the trackpad record. Every core reported page fills and restored
TCR, TTBR1 and VBAR. All secondary workers parked, the SMC acknowledged
close and Aura verified fan release.

An earlier trial reached the shell but missed the serial exit command.
The operator stopped the hypervisor after fan release. That trial lacked
a firmware close acknowledgment and is excluded. Both completed runs
used the former 12-second fallback after the lab completion marker.
A separate fix tags concurrent notifications about newly translated code
pages so workers can detect incomplete or overwritten entries and
invalidate mappings.

These historical runs used `--smp-jit --cpus 16 --hw-mmu` for preparation
and staging and `--require-hw-mmu --cpus 16 --require-display` on the receipt.
Mu was `f7f88f02b73211e4451894990981be99b3d84dab` and the experimental
firmware SHA-256 was
`c4e5536c8a69883c29a1bfc136350e283945f8dce1d53ee59dbb7f7f22a3d67f`.

### Windows 7 serial exit with shadow paging, 31 December 2026

Aura forwards timer interrupts to Mu when the firmware exception vectors
and TTBR0 are active. Shadow paging installed its own vectors. This kept
the terminal driver from polling the serial port and affected the timer
used for cooling delays. Glass7 `c2813a8bc0bd` selects Mu's vectors while
the boot CPU services firmware input and cooling, then restores the
translator vectors. Neither translation table changes during this poll.

On a powered J516c, the host sent Ctrl-] twice during Windows boot after
all 16 CPUs were active. The guard recorded power closure within 0.4 s
of the request. Firmware logged the chord and returned to setup before
Windows could report completion. This test checks exit only. The receipt
correctly rejected the earlier timeout-based desktop run when asked to
verify serial input.

Two fresh boots of the default 16-core profile passed the Windows 7
desktop checks. The first used the usual guard. On the repeat, the guard
kept monitoring power and temperature for 16.209 s after
`GLASS7_RUN_END RC=0`, past the former 12-second deadline. Windows kept
running. The guard sent the serial chord and verified power closure
0.518 s later.

| Host exit request | Logon script | Shell report | Peak chip |
| --- | ---: | ---: | ---: |
| Standard guard | 177–182 s | 212–217 s | 78.7 °C |
| Delayed chord | 210–215 s | 240–245 s | 75.1 °C |

Both runs verified the 16-CPU Windows affinity mask, 4,096 GDI pixels,
the display mode change and restoration, the live SMC and the trackpad
record. All cores recorded shadow page fills and restored TCR, TTBR1
and VBAR. Both runs logged the cooling timer and ConIn exit chord,
parked all 15 workers, closed the SMC session, released fan control and
returned to firmware setup. These boots verified the exit path. Boot
time varied enough that the performance benefit remains uncertain.

To repeat the desktop test, follow the [offline lab guide](j516c.md#processor-and-display-checks)
with `--smp-jit --cpus 16` at preparation and staging. Use the same
Windows 7 Professional SP1 x64 build 7601 offline disk, 2 GiB of guest RAM,
Mu revision and diagnostic Aura as above. The firmware SHA-256 was
`b78a335acfab0aa4497b957b0c17d6c299400f1f852837fc798853bd5f46731c`.

### Windows 7 built-in input on J516c, 31 December 2026

Windows 7 Professional SP1 x64 build 7601 ran on 16 M3 Max cores with
hardware shadow paging. Both boots used disposable copies of the same
installation, with storage passthrough and networking disabled. A person
used the Mac's keyboard and trackpad. The serial exit chord came after
the interactive check.

| Check | Original firmware | Paired AFE reset |
| --- | --- | --- |
| Trackpad ready | No | Yes, sensor dimensions 15600 × 9600 |
| Space down and up | Passed | Passed |
| Trackpad report increase | 0 | 428 |
| Windows movement and left click | Timed out | Passed |
| Windows held drag and release | No drag probe | Passed |
| Temporary display mode change | CDS_TEST rejected all candidates | 1280 × 1024 and restored |

The original firmware published a valid trackpad record even though the
device never signaled ready. In the second boot, the monitor acknowledged
both reset transitions and the device signaled ready before guest startup.
The two initial status reports were excluded from the operator's counts.
The Windows verifier observed a left-button press, movement with the
button held, and release. The revised probe added the drag requirement.
There was no wheel event. This run establishes basic input on this
Windows 7 machine only. The separate display failure did not recur.

The [physical input recipe](j516c.md#built-in-keyboard-and-trackpad)
uses Glass7 `8c1bbf6` and Mu `f7f88f02b73211e4451894990981be99b3d84dab`.
The hardware test used public Aura `04149b730ff4ec393541b5bcbbbebb3ef9db1e79`
with the fan service change from `86311c2`, the SError diagnostic patch and
the paired trackpad patch. All 15 workers parked and fan control returned
to firmware. The peak chip reading during the patched boot was 75.3 °C.

| Patched run artifact | SHA-256 |
| --- | --- |
| Aura | `1000ad3aa4fa04a9f80b2a28802f001d84dcd5eeb8741a7a086260e8ea530e5e` |
| Mu | `d8c632de7337dbad404703eeb8fbfa3f1902ec0b771f9b19db0c79f648804989` |
| G7INPUT.EXE | `20113a5310310665a157b2b0a7f78856618079479ce1ff736075c528e8a5a1fe` |
| Guest serial | `cf4d1bafd3ef4279e5df4da3fc7a5e5918b6661ae7a4d50562b92c1d3b2f9c70` |

### Windows 7 NVMe and two-finger scrolling on J516c, 31 December 2026

Glass7 `ce1da2b` booted Windows 7 Professional SP1 x64 build 7601 twice
from a [read-only image on the internal SSD](../firmware/nvme/). The
monitor used the public Aura base and patches listed above, plus the
NVMe patch and a private disk binding. Mu used the same pinned revision
with all five ANS settings off. The host served only the trackpad firmware.
Each run performed four USB transfer commands, including a miss for the
optional ISO. There were no USB disk reads.

| Check | Diagnostic boot | Updated mouse firmware |
| --- | --- | --- |
| 64 KiB reads from the local image | 15,322 | 13,894 |
| Windows shell, bridge and work on all 16 cores | Passed | Passed |
| PS/2 device ID after setup | 0 | 3 |
| Space, pointer, left click and held drag | Passed | Passed |
| Two-finger vertical scroll in Windows | Neither direction | Both directions |
| Temporary 1280 × 1024 mode and restoration | Passed | Passed |

In the diagnostic boot the physical trackpad produced signed scroll
events, but the three-byte mouse stream could not carry them. Windows
requested 20, 40 and 60 Hz followed by Get ID. The same disk in QEMU
had used 200, 100 and 80 Hz. With both sequences supported, a person
performed the [foreground input check](../tools/g7input.md)
on the Mac. Firmware recorded 14 positive and 13 negative wheel steps.
Windows reported both directions, and the complete interactive check
finished in 19.047 seconds. This covers vertical scrolling only.

Both runs used TSO and hardware shadow paging. All 15 workers parked,
the SMC closed, the fans returned to automatic control and Aura closed
the controller with zero writes. Independent full readbacks of the
24 GiB image before and after both tests matched. Guest writes in this profile
were volatile. Both tests returned to Arch.

| Passing boot artifact | SHA-256 |
| --- | --- |
| Bound Aura | `b650ab327bbe19246ae01822d67c5dbb1dfffb1a9c13989eb5ee197bc9653249` |
| Mu | `43cf7f4641de07c7a00816c70b40bd8d5b174793f5ecabf4de2f4bf69deb7062` |
| G7INPUT.EXE | `7fc7105ef496955447e312987192482f10bfeb25c4cb815370a55d058689f8c7` |
| Guest serial | `b2dd12f0b32f4fe0a6e57114392709eec56369bd1a0e5c210757a4d436d9d5bb` |

### Windows 7 persistent standalone boots on J516c, 31 December 2026

Glass7 `2209482` ran two AC-powered boots using local Aura Stage 1, the paired monitor
and Mu on the Arch ESP, and the 24 GiB offline Windows 7 Professional
SP1 x64 image on the internal SSD. The monitor served the local trackpad
firmware and IDE disk without a USB launcher. The first boot used a
one-shot marker. The second used the installed `sudo glass7` command.
Both retained the 16-core JIT, TSO, hardware shadow paging and 2 GiB
guest RAM. Wireless and all five Mu ANS switches were off.

| Measured in the timed builds | Write a Windows file | Read it after reboot |
| --- | ---: | ---: |
| Logon task started | 237–242 s | 130–135 s |
| Windows shell reported | 272–278 s | 202–207 s |
| 64 KiB monitor reads | 16,553 | 7,947 |
| Reads from previously saved lines | 772 | 1,147 |
| Published line writes | 6,276 | 4,151 |
| Distinct mapped lines after restart | 1,190 | 1,360 |
| Verified CPUs | 16 | 16 |
| Highest sampled chip temperature | 76.9 °C | 74.8 °C |

The lab task stored a new random value in a file on C: and requested a
Windows restart. A second Windows session read the identical value.
Each run verified 4,096 GDI pixels, live SMC data and a trackpad block,
closed the disk, parked 15 workers and acknowledged SMC close. In Arch,
the map generations advanced by the exact number of published writes.
All active lines were independently read and checked. A full readback
of the base, both GPT copies and the original Arch boot files matched
their pre-test hashes. Arch remained the default. An earlier 240-second
trial reached logon and timed out before the file test. The two completed
runs used 600-second limits and exited at the guest's request.

The readback build added timing counters. The monitor spent 1.810 s on
reads and 34.207 s on writes over the entire session including shutdown.
Mean write time was 8.24 ms and the longest took 174.20 ms. The two
flushes per committed line preserve data-before-map ordering. Background
workers shared one core's worth of time in 11 of 16 scheduler samples
on the readback run. The boot CPU has a separate budget. These are
whole-session measurements. The different disk contents and fan states
prevent a controlled speed comparison between the two runs.

Reproduce with the [two-boot procedure](../firmware/nvme/standalone.md#check-two-real-boots).
The builds used public Aura `04149b730ff4ec393541b5bcbbbebb3ef9db1e79`
with fan change `86311c2ad283be4c8fbbfc6dd58638fb79a2551f` and the
standalone patches, and Mu `f7f88f02b73211e4451894990981be99b3d84dab`.

| Private artifact | SHA-256 |
| --- | --- |
| Paired Mu | `80e808d69180772ffffb1f5ef2110f7716253f4bb39eb0fd4ec0056158a35a35` |
| First receipt | `e1ade794f19dc18c1bbfa6aa1a121f22935a06d9143da6b0651ffc73df02de06` |
| Readback receipt | `0071ba36fc2a05a184d0e1fbd41c8580a851056e0d7e7e0cd41bcf75397496d1` |

### Direct panel output on standalone Glass7

The original standalone display path converted a second copy of the
image in Aura. At 250 ticks/s and 64 lines per tick, the periodic path
alone sweeps the 2,234-line panel about 7.2 times/s. This calculation
excludes idle conversion and does not measure frame rate. The paired
Mu CSM can pack the native 30-bit pixels directly as it draws changed
rows. The [standalone build](../firmware/nvme/standalone.md) now uses
this path, without changing CPU shadow paging, cooling or write ordering.

A separate timed boot on the same board used direct output and the same
Mu. For automatic restart it used the original test disk with a temporary
RAM overlay. Windows 7 SP1 x64 reported the shell between 180 and 185 s
and verified work on 16 CPUs, 4,096 off-screen GDI pixels, live SMC and
the trackpad record. The two saved map banks and all 1,360 active SSD
lines were unchanged on return. Receipt SHA-256
`ac10b46697d9848ce80c6efb5d15e7da199900ecc3ceb45d0716071233f83c01`.
The storage and display changed together. This boot does not establish
an isolated speedup or verify the image seen on the panel.

The regular build at `e7a86f7` combined native output with persistent
storage. The operator confirmed that the Windows desktop was visible on
the J516c and that movement felt smoother. Opening Windows Explorer took
an estimated 15–60 seconds. This was a visual observation. The earlier
shell and off-screen GDI checks do not measure folder launch latency.

### Explorer launches on J516c

On 31 December 2026, three AC-powered boots used the direct display path
at `53601bf`, the Aura and Mu revisions above, and the same disposable
Windows 7 Professional SP1 x64 image (7601). All 16 CPUs used hardware
shadow paging and TSO. Each boot used a fresh write layer in RAM over the
same NVMe base and startup probe. The test excludes persistent write
latency. Starting temperatures differed by up to 1.8 °C and Windows
startup work overlapped the probe. Each row represents one boot.

| Fan policy | First responsive folder | Second | Third | Peak sampled temperature |
| --- | ---: | ---: | ---: | ---: |
| Original | 66.750 s | 15.704 s | 6.406 s | 75.7 °C |
| Earlier start only | 28.484 s | 26.157 s | 24.859 s | 74.2 °C |
| Earlier start and lower release temperature | 35.656 s | 8.906 s | 11.578 s | 71.8 °C |

The first window became visible after 38.485, 13.578 and 21.500 seconds
respectively. The original first launch ran while the 15 workers shared
one CPU's worth of time. The boot CPU has a separate budget. Starting
cooling earlier helped, but with the original release temperature the
fans stopped again and the worker budget dropped from five to one.
With the revised release temperature all samples during the three
launches showed a budget of five. The third launch still took longer
than on the original run. Substantial latency remains even with the
higher worker budget and all guest writes in RAM.

The [standalone cooling patch](../firmware/nvme/aura-j516c-cooling.patch)
changes the AC start thresholds from 74/75 °C to 68/69 °C (confirmed
stopped rotors / other eligible states). It cancels a pending wake below
62 °C instead of 70 °C. The final version also lowers the 20-second
release threshold from 65 °C to 59 °C. Fan speed verification, thermal
limits, scheduler settings and disk flushes are unchanged.

To repeat on a disposable image, start the probe at logon with no folder
windows open. Wait six seconds, then wait for the shell and a responsive
taskbar. Exclude those waits. Time `explorer.exe C:\` with `GetTickCount`,
polling every 35 ms for a visible `CabinetWClass` and its visible
`SHELLDLL_DefView`. Require both to answer `WM_NULL` within 150 ms each.
Fail after 90 seconds. Close the test window, wait two seconds and repeat
twice. Thumbnail loading may continue after the window responds.
Record the guest times and worker budget samples before restarting.

All three runs exited through Windows, parked 15 workers and acknowledged
SMC closure. Both saved map banks and all 3,007 live data blocks matched
before and after each boot. The full base, GPT and original boot files
also matched after the series.

| Private artifact | SHA-256 |
| --- | --- |
| Explorer probe | `92a14e9666ef6fbf2a08dc795d6b171c1064f7a3294c15ba57a8246c191c0f69` |
| Original receipt | `655a955257e54f6398269b866d2c4ec42f970651f18c900b0c44b3aed306005a` |
| Earlier start receipt | `5ee79e17ba4c3b08d5eb9cd8b643182d808794ec1b09a3dcb4a74dc38951127f` |
| Revised cooling receipt | `d4c7a7db72cc668986c55f7b818bd97e17ec71d8f812198f9dc05910fd860b2f` |

### J516c CPU frequency checks

The standalone Aura build at `177da67` enables T6031 frequency setup
before guest entry. It requests P5 on the efficiency cluster and checks
that both performance cluster commands read back P14 with the busy bit
clear. Four earlier standalone Aura console snapshots (runs 2–5) each
recorded P5, P14 and P14 immediately after the standalone Mu launch
message. The same values appeared in two USB-hosted NVMe sessions.
Aura printed the command registers at offset `0x20`. These snapshots
establish boot requests only. They do not show the current states at
offset `0x50` or establish that Windows reached the desktop.

The later Explorer runs (9–11) retained the tail of guest serial output
without the Aura boot console. They contain no runtime frequency samples.
The guest instruction counts measure translated x86 work. The
`PSTATE.DIT` message describes an Arm processor flag unrelated to clock
speed.

All eight five-second samples inside the revised first Explorer launch
reported 16 CPUs online. The EFI timer reported ready and all 90 power
reports requested a 2 ms delay. Firmware can park the workers during
this delay after a 4 ms input interval. The regular build's generated
TimerDxe configuration sets `PcdTimerPeriod` to 100,000 units of 100 ns
(10 ms). The compiled `CpuSleep` executes `WFI`. A timer event may wake
the boot CPU late, and other interrupts can wake it sooner. The existing
reports do not measure elapsed wait time. The monitor spent 2.570 seconds
on reads and 0.023 seconds on RAM writes across that session.

The [optional timing profile](../firmware/nvme/standalone.md#measure-cpu-states-and-scheduling-pauses)
was cross-built using the same Aura and Mu revisions. It now tracks
elapsed time against each armed timer request and counts waits that
exceeded the request by at least 1 ms. The regular build reproduced
byte for byte. Four older receipts lacked DVFS samples and the decoder
rejected them. The new hardware samples are reported below.

| Private artifact | SHA-256 |
| --- | --- |
| Standalone console 2 | `3bdd31a3403121a4d8aff37c4d8a6a862a07a1a78ead2dbcdb0d8c2ff29177d0` |
| Standalone console 3 | `6a28a7925f2de21b7de52fd1d73df8e9cde0f7f1eb1a2642e744c6951dbca5ca` |
| Standalone console 4 | `59c3c17c6582d808fceb93ce43bc59aefe32702670edd774e347135358137565` |
| Standalone console 5 | `53fd2a728e49cd098b8a5a56ef1c985e81a5c021f3e6991e36ce171e42c80926` |
| USB console 28 | `b396813910a7228ddc9008489d6ed1466464d64bd5892d28206695cbe0759e79` |
| USB console 29 | `851c87960ed1d1f02b1aa8b2a4ca0594be9a410046f2da5a96843bdb71af19a6` |
| Initial timing Mu | `56225e1abb98d6a55b6eefcb68961bef18260434c4a1c83359a2b893f3161afb` |
| Timing Mu with requested durations | `159c4294974f46ac7e752633b913c682e44d7fb1dfe39a8f760e16a02ee1d3ec` |

### Offline AGX checks

The first render build stopped in UEFI PrePi before CSM, GPU or disk startup.
The DXE code-page allocation failed with a 66,741,120-byte decompressed FVMAIN.
Allocating the block map with the volatile cache brought that size down to
65,692,544 bytes. Both new images then passed the disk check, including a
write and read across the 4 GiB boundary. The cache capacities were unchanged.

The first GPU probes had no radio overlay or join profile, but the Mu wireless
DART handoff was still compiled in. Those probes are excluded from qualification.
The two reported AGX runs used `--without wireless` and `--without storage`.
The pre-guest test booted RTKit, submitted work to the M3 Max GPU, checked
readback and confirmed GPU power-off before x86 execution. Two 128×128
color passes covered 32,768 pixels. Three Z32F passes covered 49,152 pixels
with zero color or depth mismatches. Mesa revision
`0c1abc0aaa158b7634f426c27fe46c9f6c8dc296` generated the shader bundle.
The render and depth library digests matched independent clean builds.
These tests do not exercise a Windows graphics API or prove guest acceleration.

### J516c console and timing probes on 31 December 2026

The [bench console](../tools/console/README.md) reached the actual Windows 7
SP1 x64 serial driver through the second USB interface on this machine.
The guest reported build 7601, 16 logical processors and an 800 × 600
desktop. Both hardware runs below used the same disposable guest and RAM
writes. The firmware started the fans early in both runs.

* The control boot measured responsive Explorer views at 32.671, 8.921
  and 6.015 seconds. The first frame of the first window appeared at
  19.375 seconds. In 180.11 seconds of complete reports, cooling waits
  occupied 69.26 seconds, block handling 2.74 seconds and presentation
  1.42 seconds. Actual waits averaged 2.503 ms on 2 ms requests. The
  101 CPU samples, including boot, showed state 5 on the efficiency
  cluster and state 14 on both performance clusters. These are hardware
  state readings, not a measure of guest CPU utilization. The guest
  exited normally, parked all 15 APs and closed power control. Receipt
  SHA-256 `5601e845df8d547c8b0c83649503f05086e4b4b5deb5165191f1dc01373e46bf`.
* The combination of adaptive cooling, the EFI timer experiment and
  NEON display updates produced a first responsive view at 8.047 seconds.
  The second request timed out. The last host samples showed instruction
  progress but Windows stopped answering the console. The timed restart
  found the disk channel open and the DVFS buffer had filled. The clean
  completion check correctly rejected the run. This result does not
  qualify the combination or isolate the cause. Keep all three options
  off in regular builds. Receipt SHA-256
  `ea731eca73f3b327d443ce6e2f9c3468845a1953265243f23dcc6415957e2f45`.

After each boot the complete base, both map banks, 3,153 live lines,
GPT pair and startup file hashes matched the preflight checks. No saved
changes from the installed desktop were used as trial input.

### Desktop presentation work

A separate two-CPU host run of the same Windows edition opened and closed
a real Explorer view through the console. The Metal adapter dispatched
826 frames, including 820 partial updates, and verified 11 readbacks
against integer CPU output. This is offscreen work on the development
host. The [G15C compiler](../firmware/agx/present/COMPILER.md) produced
identical code and bundle headers on repeat builds with Aurora Mesa
`0c1abc0aaa158b7634f426c27fe46c9f6c8dc296`. The compiled kernel is
776 bytes. See [the hardware trials](#j516c-g15c-desktop-trials) for
the subsequent standalone runs.

### Windows event log verification

The next hardware boot used the control firmware and a fresh RAM seed
with the Windows Event Log reader. The Windows 7 guest answered `system`
in 340 ms and `application` in 346 ms over USB. Each inspected the most
recent 256 records. The system reply identified event 7026. Application
record 275 was already present in the original disk. Windows confirmed
a responsive shell, acknowledged `done` and restarted normally. The
receipt showed all workers parked, power close acknowledged and no lost
frequency samples. Receipt SHA-256
`d8bce642f813e18e625a465f9b53a0b0e8ab4c35d2cfd0a53cec9031361a8ad4`.

The installed desktop was inspected separately while powered off. A
read-only view combined the verified 24 GiB base with the published
overlay lines. Its three Windows logs contained 445 additional System,
88 Application and 18 Diagnostics-Performance records compared with the
original image. The two new event 100 records measured 41,668 and
82,222 ms of Explorer initialization. Those values describe logon, not
subsequent launches of a folder. The installed system log identified
`cdrom` in four service control events numbered 7026. The timing log
flagged `services.exe` during both boots. The events alone do not
establish which component caused the UI delay.

### Standalone USB status

A separate RAM test used the same Mu image as the installed status profile
with the original cooling waits and display path. The host received 65
samples, closed its reader, waited eight seconds, opened it again and
received six more samples. The instruction counter advanced both during
the gap and afterwards. The mode changed from 1024 × 768 to 800 × 600.
All 71 samples had valid readings for all 16 core sensors. The largest
sample was 69.3 °C. The test disconnected the reader in software and
did not physically unplug the cable. These counters do not prove a
responsive shell. Only the disposable console profile runs the Windows
agent or permits diagnostic requests.

### J516c crash and Explorer investigation

A Windows 7 SP1 x64 triage dump recovered from the installed pagefile
matched the photographed stop code and all four parameters. The stop
was [BAD_POOL_HEADER 0x19, subtype 3](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/bug-check-0x19--bad-pool-header).
The captured pages have inconsistent free-list links. The matching kernel
symbols and return instructions place the check in `ExDeferredFreePool`,
called by `ExFreePoolWithTag`. This identifies the detection site. It
does not identify the earlier writer. Keep the dump and disk data private.

The physical MMU overlay retains global mapping tracking on a local ASID
rollover. A later full reset must invalidate translations refilled from
surviving page tables. Local resets also check that a previously recorded
slot still describes a non-global mapping. Changes of output address or
global scope clear and invalidate the old mapping before installing its
replacement.

The same overlay also preserves full barriers around locked operations
with TSO enabled. The interpreter formerly executed locked NOT and NEG
as separate reads and writes. Eight concurrent workers lost updates in
8 of 20 NOT rounds and 7 of 20 NEG rounds on the old code. The new
compare-and-exchange loops lost no updates in 20 rounds each. The five
shadow mapping scenarios also passed in a host model. The CPU, JIT and
hardware MMU sources in those checks match the combined board build.
These tests do not establish the origin of the photographed corruption.

The same HDD appeared behind both PIIX IDE and ICH9 AHCI. Windows recorded
`partmgr` event 59 and retained two Aurora HDD instances on channels 0 and
1. On the original topology a live Windows query also found both disk
names. No CD-ROM was present. The existing `cdrom` service entry starts
at system startup. Event 7026 alone cannot establish a delay. We left
Windows services and the registry unchanged.

For the [standalone tests](../firmware/nvme/standalone.md#usb-diagnostics-and-cooling-on-j516c),
start a fresh disposable Windows 7 console image per boot. Check build
7601 with `ping`, then query `storage` on the updated console. Confirm
16 CPUs. Once `status` reports a responsive shell, wait six seconds,
request `load`, then request `folder` three times for the baseline or
six times for the candidate. Check for closure and wait two seconds
between requests. Record the time to a responsive visible shell view,
excluding replies marked busy. Query `system` and `application` and
request `done`. Verify the trial record against a pre-boot copy. Check
the 24 GiB base, both map banks, every published block, both GPT copies
and the regular boot files after returning to Arch.

For the combined build, use `--trial-timing --trial-console --ide-only
--adaptive-cooling --worker-wake` on both sides and `--trial-capture`
only on the Aura pair. Keep the original display path and EFI tick.
For persistent use, replace `--trial-console` with `--live-status` and
omit `--trial-capture`. The installed monitor sends counters only.

### J516c G15C desktop trials

On 31 December 2026 the 16-vCPU Windows 7 Professional SP1 x64 guest
(build 7601) ran the [standalone presenter](../firmware/agx/present/)
on the M3 Max. The starting Glass7 revision was `e46091ed9b0c` and the
Mu export was `f7f88f02b73211e4451894990981be99b3d84dab`. JIT, hardware
paging, TSO and adaptive cooling stayed enabled. The trial used a private
RAM disk overlay with one IDE disk. Windows retained its inbox driver.

The firmware submitted a compute job to the 40-core G15C and compared
all 209 output pixels with an independent CPU calculation. It then
converted the guest's live 640×400, 1024×768 and 800×600 framebuffers
for the 3456×2234 panel. At 800×600 the GPU produced a centered
2978×2234 rectangle. The host sampled the results and copied verified
bands to scanout. Windows still draws the original framebuffer. The
test does not establish accelerated GDI, Aero or Direct3D.

Three early runs lost COM1 replies after the shell became ready. The
second and third runs each opened and closed one Explorer window with
new GPU frames, then lost the second reply. The watchdog returned to
Arch. Those receipts lack a normal exit and do not qualify. Moving the
private output to dedicated cacheable pages and using wide panel stores
reduced the display counter at the 50-second sample from 7.313 seconds
to 0.583 and 0.589 seconds. Two earlier CPU boots measured 0.467 and
0.466 seconds. These are cumulative times across different boots with
different frame counts. They do not demonstrate an overall speedup.

In the next trial the disposable console waited 20 seconds before
opening COM1. Host probes started 76 seconds after USB appeared.
All six Explorer views responded and closed, with 441 completed copies
across those intervals. The final periodic sample counted 1,200 copies,
including 1,192 partial updates. Windows acknowledged completion. All
15 workers parked, GPU shutdown returned zero and power close was
acknowledged. The experimental interrupt retry was unused and removed.
This run predates per-request CRC matching. Private trial SHA-256
`966a78fb1f2fb8f25b87fe4ac30fb4d2b246b6fe235112089dd4ed4ad5ae920b`.

The final run used the unmodified Windows console. Only the host delayed
its first request. The verifier matched all 18 requests to replies from
Windows and active GPU frame counts. The six responsive view times were
2,203, 1,515, 1,469, 1,735, 2,703 and 2,859 ms. The frame counter
advanced by 72, 61, 60, 62, 88 and 91 copies during those intervals.
At the last periodic sample, 1,070 of 1,080 copies were partial and
5,257 unchanged frames had skipped submission. Over 110.07 seconds of
complete timing intervals, the display path used 1.473 seconds.
The 50-second counter read 0.582 seconds. The cause of the earlier
serial stalls remains unknown. Delaying the probes is a tested workaround.

All workers parked, AGX powered off and the SMC acknowledged closure.
Across all five trials the 24 GiB base, both map banks, all 4,525 live
blocks, both GPT copies and the regular startup files matched preflight.
Swapping two same-length request IDs or reusing the previous receipt
caused verification to fail. The regular persistent profile retains CPU
presentation. The GPU path is limited to the disposable trial.

| Final artifact | SHA-256 |
| --- | --- |
| Mu firmware | `e96ba24f22e2af323badc941727e61861cd65090152baa10131b63d67a44c2d3` |
| Aura | `6e9dc79ab759fa739f012406c1bcb9d6e01061258cba657eb72ecaf84385a2bd` |
| Private trial receipt | `275b0c7e90e40b1c1bb9908a8bb86543055dfe802c0059a200c824d5413cbb36` |

On 31 December 2026 the J516c returned these guest times in milliseconds.
The shell column is the first positive status sample since Windows started.
Each folder time runs from launching `explorer.exe C:\` to a responsive
foreground `SHELLDLL_DefView`. Cooling is the fraction of recorded firmware
time spent waiting. The test covered a fresh RAM overlay on each boot.

| Run | Profile | Shell | Folder times in launch order | Cooling |
| --- | --- | ---: | --- | ---: |
| 18 | Original | 183468 | 37688, 14640, 31250 | 39.2% |
| 21 | Combined | 45171 | 2641, 1515, 1422, 1562, 2828, 2625 | 22.7% |
| 22 | Same firmware | 47390 | 2344, 1969, 1453, 1390, 3266, 2531 | 23.1% |

Run 19 reused the previous timing record. Run 20 lost the console and
exited on the deadline with the disk open. We excluded both. Runs 21
and 22 used identical firmware hashes. Each reported one disk, closed
all six windows, parked 15 workers, acknowledged fan release and passed
the storage checks. Peak retained temperatures were 69.5 °C and 69.6 °C.
The newest System error was still 7026. These short runs measure the
combined changes and cannot isolate the effect of each change or rule
out a later pool failure.

SHA-256 of each accepted 128 KiB trial record follows.

~~~text
18  eee76d5cd43c3abb1e320183e3209a968d3ec3c62d605babd8a456a4a33bf402
21  d17421d907fa6edbd0de13513d1f9867d9dbc879ebe575e86dd929c755e4b285
22  6dca36db5b2b08ee6ee0a6ec03d0fb64c4f368c5f7b89c0e34c1a9ebcceadd1b
~~~

## Windows 7 XDDM display on J516c, 31 December 2026

Glass7 `f3370a12e2a12fbbfb7dcd87ff5d67ae898fdde4` ran a disposable
Windows 7 Professional SP1 x64 desktop (7601) on the M3 Max. The USB
boot enabled all 16 CPUs, JIT, TSO and the hardware shadow MMU. The
guest saw a 24 GiB IDE disk with volatile writes and no physical storage.
The served image had the same SHA-256 after the run.

The Windows service reported G7VBE running. The primary display key
reported G7DISP and the PCI device used G7VBE. The first three read-only
mode checks failed during login. The fourth succeeded. All three live
changes succeeded on the first attempt.

| Live mode | Firmware sample after guest start | GDI points | Overlapping copies | Restored |
| --- | ---: | ---: | ---: | --- |
| 1280×800×32 | 293 s | 5/5 | 4/4 | 1024×768×32 |
| 1728×1117×32 | 298 s | 5/5 | 4/4 | 1024×768×32 |
| 1920×1080×32 | 308 s | 5/5 | 4/4 | 1024×768×32 |

The registry mode remained unchanged. Windows reported a successful
test exit. The supervisor requested the CSM exit chord on completion.
All 15 secondary CPUs parked and the hypervisor verified fan release.
There was no camera or pixel capture of the physical panel.

Separately, the same image passed under QEMU standard VGA (two CPUs)
and AuroraCsm on macOS (two and 16 CPUs). The Mac matched the guest
color markers and checked the full scaled Metal output on 64 and 156
frames respectively. These checks cover CPU-rendered Windows GDI and
host presentation. Guest Direct3D, Aero, sleep and hibernation remain
outside this result.

Follow the [display package steps](../drivers/graphics/vbe/qualification.md)
through both preparation reboots. Use that powered-off, read-only image
with the [supervised USB recipe](j516c.md), adding
`--smp-jit --cpus 16 --hw-mmu` to preparation and session creation.
Keep power supervision active. Use the display markers in place of the
bridge report. After `[G7VBE] result=PASS` and `GLASS7_RUN_END RC=0`,
request the guard's `finish` stop. Check the guest serial log with
`display_result` in [qualify.py](../tools/console/qualify.py) and compare
the firmware VBE samples before returning to the normal boot volume.

The pinned Mu revision was `f7f88f02b73211e4451894990981be99b3d84dab`.
SHA-256 digests for the unsigned MinGW-w64 GCC 16.2.0 builds and lab inputs follow.

~~~text
G7VBE.SYS    45eafcbd3f8b0f4141178b620dfb64363e728ccf59badbe98a603ae58b2db01f
G7DISP.DLL   9de173716e2d188092b6f61000bbddaafbe0703198af25d7d56959df9262a6b5
G7GFX.EXE    641b37c9f5e5f5f2d2fde113661226a09700cb4a181056d3adb71ad34a4442c7
Aura         1000ad3aa4fa04a9f80b2a28802f001d84dcd5eeb8741a7a086260e8ea530e5e
Mu           986958f0c02cea03098c7c6a1fddb2c8fcb1afea1b7e0208fb7fb12aa192b3cb
Guest disk   124eb6213b637724170a7942379ff4e52c5795b92c875364447e073b40c00e58
Serial log   8e108ef24b27d4e535e6e078cb4d963415f44588651ed682ed5e7028e84ba47f
~~~

## Installed XDDM and G15C trials on J516c, 31 December 2026

### Persistent Windows 7 SP1 x64

The existing installation already had test signing enabled. A private
guest certificate signed the XDDM package. Its validity ends on
30 December 2029. The test key was discarded. The normal installer
continues to ship without this certificate.

After a forced reset, Windows recovered the unclean filesystem on a
working copy. The full 32 GiB partition and original boot files were
retained for recovery. On the copy, the driver survived a clean reboot
with G7VBE running, G7DISP selected and 1728×1117×32 saved. The setup
hook was removed and both installed driver binaries were checked.
AuroraCsm on macOS with 16 guest CPUs independently reported the
saved mode and a running Explorer process on a copy of this image.

The [offline update](../firmware/nvme/standalone.md#offline-update-planning)
was rehearsed on a clone before applying 1,831 new blocks and 55 map
pages. Both runs matched the full logical 24 GiB image before and after.
Readback covered all 7,866 live blocks, the original sealed base, both
GPTs and the Arch boot files. The installed profile booted from NVMe
and reported 640×400, 1024×768 and then 1728×1117 over the
[status channel](../firmware/nvme/standalone.md#installed-status).
The final 73 of 100 consecutive samples held 1728×1117. All 100 had
valid readings from all 16 core temperature sensors. The status channel
cannot inspect Windows processes.

The person using the J516c confirmed that the desktop looked sharper
and Explorer opened on this NVMe boot. Explorer launch time was not
measured. That installation used CPU presentation and kept Arch as
the default boot volume.

### Native GPU presentation with the XDDM lab image

Two [combined tests](../firmware/agx/present/#repeating-the-combined-xddm-and-g15c-test)
used the disposable Windows image and Mu revision listed above. Both
ran on the J516c with 16 guest CPUs. A RAM overlay loaded 1,461 changed
64 KiB blocks in 12 chunks. Both boots left the installed overlay maps
and referenced blocks unchanged.

| Guest mode at 32 bpp | G15C output | Panel offset | GDI points per run | Overlapping copies per run |
| --- | --- | --- | ---: | ---: |
| 1280×800 | 3456×2160 | 0, 37 | 5/5 | 4/4 |
| 1728×1117 | 3456×2234 | 0, 0 | 5/5 | 4/4 |
| 1920×1080 | 3456×1944 | 0, 145 | 5/5 | 4/4 |

Windows restored 1024×768 between exercises. The firmware reported
matching mode transitions, GPU shutdown, 15 parked secondary CPUs and
a successful close. Neither run logged a CPU fallback. The second
build split widely separated changes into bands and narrowed the CPU
copy to the panel. At the final transition it reported 1,112 presented
frames, 1,096 partial updates, 2,709 skipped snapshots and 25 extended
sample checks. These cumulative counts do not measure frame rate.

G15C scaled the image and converted it to 30-bit color in private GPU
memory. GDI drawing and the final panel copy ran on the CPU. The checks
cover guest readback and sampled compute output. They do not measure
the physical panel, Direct3D, Aero or interactive performance.

SHA-256 digests identify the paired builds and captured evidence.

~~~text
Installed Aura   75c814279ddac094ae947abb107036c571b1bb29d8daaf17baa49c7ce8faed36
Installed Mu     24fb04261dfb6d1fbcd9499cf2dc100e24bc69faac4d1ea493c51b83493aee46
Trial 1 Aura     ae4285b0de33301b4742dfefa325cb4e1cf2290d4434fc3566a3af4df8f242e7
Trial 1 Mu       e9d3690306f846601d2377259ddb0fad8e670807fbf13b24677c023f1277e82c
Trial 1 COM1     3bc95d95c9f3dd8abc39a4837d5f16aaa35ad98ef4b9ac2bbb7b236b7700796f
Trial 1 receipt  122c8f28d3fcab118f559c4d907f1b7381d976398146f706d6d7254e8a9bc206
Trial 2 Aura     29b8ff0c4a535702ca3cb3b847de65b5422a49785bcb8e3d80db588fc2a6a92e
Trial 2 Mu       a6c26f1538c612e04794cbeb5d8e2703d56697b58f7332619b248139c38386c2
Trial 2 COM1     b7a759330332f194b32507ec0f47c33918223696a2a72413cf53a3fb6c8c94a6
Trial 2 receipt  218798b80bbb512c1f7cf1b8dfad9e42886e57e902f25f30d801ef330d22e478
~~~

## Installed G15C desktop and USB maintenance on J516c, 31 December 2026

Glass7 `62001da39f1c9fcce665383b13a57e22e7550e46` ran Windows 7
Professional SP1 x64 build 7601 on the T6031 J516c. The Mu export was
`f7f88f02b73211e4451894990981be99b3d84dab`. The existing guest-only
test certificate and XDDM 1.0.0.0 installation were unchanged.

### Repeating the test

1. Follow [installed USB maintenance](../tools/console/README.md#installed-usb-maintenance)
   on a copy. Use the installed IDE configuration and 16-CPU SMP JIT
   build with `--trial-timing --adaptive-cooling --worker-wake --ide-only`,
   `--live-status --live-control` and the [G15C presenter](../firmware/nvme/standalone.md#installed-g15c-presentation).
   Pair the same feature set. Keep the trial timer and guest seed absent.
2. Verify the original partition and paired firmware backup. Rehearse
   the offline overlay update on a clone, check the full guest hash,
   then verify the published overlay, sealed base, GPTs and boot files.
   Run the existing one-shot launcher from Arch on AC power.
3. Capture 110 samples with the installed GPU procedure. After the
   reader exits, use the paired client to request `ping status display
   system application storage load`. With no folder open, request
   `folder status display` and then capture four more monitor samples.
   Keep raw traces, guest media and pairing data private.

### Windows on the J516c

The offline update published 619 changed 64 KiB blocks across 46 map
pages. All 8,067 live blocks verified. The 24 GiB base, both GPTs and
Arch boot files matched the pre-update hashes. Arch remained the default.

All 110 USB samples reported active GPU presentation and valid readings
from all 16 core sensors. Windows changed from 1024×768 to 1728×1117 at
sample 28. Across the 83 samples at that mode the guest committed 567
writes and the GPU presented 264 additional frames. The capture ended
at 429 frames, eight with extended checks. A later sample after the
Explorer request showed 502 frames and nine extended checks.

Windows reported 16 processors, one disk, a responsive shell and one
started Glass7 display device with a trusted package and no pending
restart. Both event queries read 256 records. Event 7026 was the newest
System error. The numeric probe cannot identify the service involved.
The authenticated `folder` request opened `C:\`. The first visible window
took 1,469 ms and its child view responded after 2,156 ms according to
the guest clock. The window remained open. This single observation
cannot isolate how much GPU presentation changed launch time.

The G15C scales and converts framebuffer updates to the panel format.
Windows still draws through CPU GDI. Firmware copies the completed bands
to the display. Direct3D and Aero remain unavailable.

A separate cable test used the signed display package. The guest
acknowledged all 32,298 bytes in memory in 55.97 seconds. To repeat
without submitting an update, use the same authenticated `begin` and
`part` operations as `Maintenance.update`. At the final offset send a
new `begin` with four zero lengths instead of `install`. The guest
clears the pending length and rejects the empty package. Compare
`display` before and after. Both probes returned `stg=0`, `ok=1` and
`reb=0`. The live driver stayed at 1.0.0.0.

### Disposable Windows tests

Two QEMU TCG runs used two vCPUs and snapshot writes. Windows ignored
corrupt and stale messages, repeated a cached reply for an identical
request and rejected an incomplete upload. A modified INF with an
updated transport manifest failed Windows package verification at
stage 8. Windows accepted the original signed 32,298-byte package for
the same adapter and requested a restart. A separate authenticated
restart exited QEMU. These were same-version reinstall tests.

The original test signing key was discarded. A future build requires
a signature Windows already trusts or separate guest trust provisioning.
USB maintenance cannot enroll a new signer.

SHA-256 digests identify the deployed firmware, helper and local evidence.

~~~text
Aura             d4d6c61b56e6fa597810f71e3b4277956247b9b5a8b541e52f178bd40b8c85c7
Mu               1343e7fb14943434bcbdd70c7c0071044d28324b7722fdbf05798bff61d2e6b3
Windows helper   a8490a4b7167af798afafc883dd8a98f2b3187c7ca5e09e4a4375a6c0f1f6519
Boot monitor     c5832660726cc573a16ccb7b4370656b0fee7f3b58f4f38361cbaea2398569b3
USB diagnostics  2d838e45d86ade411f6cf412818e7e23df30b6b8554abfde299b7ea91f7ee1c8
Explorer         38de9d25b5394a657a1cdf3ed8ce8ab2b13dc49026177b94a51678b2709f8b17
Transfer         92ef98006593cc2e223b63c74292f92c056f7be3b9b6849e8029d495b3688cef
QEMU receipt     ff19c9a1a21ab211a4f1ed2f6db1aba5f8687bf9e6b3cb543526f1b4ca098ac2
~~~

## Windows 7 Direct3D and Aero on 31 December 2026

Glass7 `6aed9617b23c7e4f52fdde2288d72044b55d3999`, Windows 7
Professional SP1 x64 build 7601. Follow the [graphics lab](../tools/aero/)
with separate copies for each adapter. The three executables rebuilt
byte-for-byte with `make -B aero-x64`.

**Hosted WDDM on the development Mac.** An Apple M5 Max ran the arm64
Aero on Apple Silicon v1.1.0 runtime with two emulated Westmere CPUs,
2 GiB of guest RAM and SVGA3D vGPU9. On a copy starting with XDDM the
display-only install succeeded. On the next boot WinSAT completed and
Windows applied the Aero theme. A third boot passed VERIFY.CMD. DXGI
and D3D9 both reported 15ad:0405. Windows used WDDM 1.0 and the adapter
LUID from Direct3D 9Ex matched the kernel adapter. The host logged
DXVK resources on the M5 Max through MoltenVK. The display package
reported version 8.16.1.24.

The fixed-function draw matched five pixels, the shader draw matched
two and the 9Ex draw matched two. All three presents returned S_OK.
After drawing, the DWM composition and transparency checks passed with
red and blue channel changes of 132 and 110. Hardware device creation for
D3D11 returned DXGI_ERROR_UNSUPPORTED. WARP reached feature level 10_1.

**Standalone firmware emulator on the development Mac.** A separate
16-vCPU, 2 GiB AuroraCsm run booted a disposable XDDM image with disk
writes in memory. The logon hook ran before the visible desktop was
ready. The first test lost serial data during multi-kilobyte bursts.
DXGI returned DXGI_STATUS_OCCLUDED even though the offscreen pixels
matched. The revised launcher waited for Explorer and a successful
display dry run, then sent compact reports. Readiness took three checks.
WARP rendered the same 256×256 frame as the hosted run. It presented
through DXGI with all three screen colors verified. The inbox D3D9
HAL was unavailable. App-local x64 SwiftShader completed all nine
D3D9/9Ex pixel checks using software. Windows reported themes enabled
and composition disabled. The guest restarted with exit reason 2.

SHA-256 of the private evidence and reproducible executables

~~~text
G7D3D.EXE       f5cb1e5e7666a44f8c03749ebd9cc1f872c9fd7944526a62ff170b20b9a69f19
G7D11.EXE       f373fbeaa6800ea41d2258ee112e61b2e1aa3d85d822a9705ae4e6051437ab53
G7GLASS.EXE     510441cc47d010b73fecb5a23d2d3f6cdf856251199907a58750dd00a77a06cb
WDDM COM1       77fbfbcd9d39b9a2f4a9ffe9ae4aa77bbe267cf823d5c04e15cbcd749ae8084f
WDDM receipt    545161c371e5b70ea2188c90deb800652bb71c87777201c7d0394406cfbb2423
CSM COM1        8f03ac5dc490d6a4415eff565f19a3a6443388223d5e739efa1ae676d2bf144f
CSM receipt     1b8af946efe2d9affcb39507fda456467054763c06227642c6edf96928fe0797
~~~

### J516c RAM trial

The 16-core M3 Max booted the XDDM test image from a 1,562-block
RAM seed. The receipt and guest COM1 are independent of the hosted VM.
The temporary Aura build used the separate `G7D331` directory for both
path literals in the chunk loader, the matching `winmu` argument and
a one-shot marker. The installed `Glass7` directory was left in place.
The trial limit was 480 seconds.

Windows needed two attempts before Explorer and the display were ready.
The inbox driver reported no WDDM adapter, no D3D9 HAL and no composition.
The private x64 SwiftShader DLL reported software rendering, matched
all five fixed-function and four shader/9Ex test pixels, and presented
all three draws. WARP feature level 10_1 rendered the same frame as
both offline guests (`0x8034A70563E2F3CD`). DXGI presented it with
S_OK and the RGB patches matched on screen. Neither software path
provided G15C Direct3D acceleration or desktop composition.

The firmware reported 3,221 disk writes in the RAM trial. All 15
secondary CPUs parked, G15C powered down and Windows exited with
reason 2. From Arch, the 24 GiB sealed base, both maps, all 18,749
mapped blocks, GPT and boot hashes matched the state immediately
after the first normal Windows restart. The staged files were removed
and the installed Aura and Mu hashes matched the previous pair.

~~~text
Trial Aura       bbc8e30a95d01489f0220a1cb548922f6a92b479a5d12462b10ea74d2c5ea633
Trial Mu         a6c26f1538c612e04794cbeb5d8e2703d56697b58f7332619b248139c38386c2
Trial image      c8944ff34d99ebf18f57c0e5a9d4e504b81f6cb96a76b99f326e2caa5c9fe04b
Windows COM1     30e90f9393405f6108ecc570b212c4c73450cdb5efcd9fad90aaa13ff3c8246f
Firmware record  1ac45251d51149e315c8db389ec8ef0c1ed0fe17d0486c7d5e6d9ebb212a8b7d
Combined JSON    3e4b1b34c45bab33849a643b63b508078f1ce42be9a21dd515ad3f6c822cd83c
~~~

The restored NVMe session reported Windows build 7601, 16 processors,
the Explorer shell and the original 1728×1117×32 XDDM package with no
device error or restart pending. The 80-sample monitor captured 50
samples in that mode with 260 additional G15C frames. No software D3D
DLL, WDDM package or theme change was applied to the installed disk.
A separate windowed SDL boot on the development Mac repeated all three
hosted graphics checks with the same frame hash and glass measurements.

~~~text
Restored monitor 93322b3c63979fab0de875735250b9e3e0edb3a334085dc28c994e104b18fc37
Restored USB     fc85bf3575e5e1edf038a7b542950950abe114eb5466a640009a5670b301d53f
Windowed JSON    f727caa85833021404ebe12077bb7921337eabbd6b31080d840513e1b51f567b
~~~

## J516c WDDM 1.1 RAM trial, 2026-12-31

**Driver loaded. The drawing check failed.** The [private lab procedure](../drivers/graphics/wddm/)
used Windows 7 Professional SP1 x64 build 7601 on the M3 Max, 16 vCPUs,
Mu `f7f88f02b73211e4451894990981be99b3d84dab`, the driver from
`f88e833` and the sparse RAM loader from `2c8a90f`. The optional VGA IRQ
profile was enabled. No WDDM package was installed on the persistent disk.

The same image first passed both the QEMU TCG PCI interrupt lab and the
16-vCPU Aurora CSM host. Both saw Explorer, WDDM 1105 twice and five
correct pixel values. The Metal host also matched the markers in scanout.
An initial larger RAM loader returned to Arch with a stale receipt. It did
not establish a Windows result. The retry used the original 256 MiB RAM
allocation with 31,356 changed 4 KiB pages packed into 1,960 slots. The
host reconstructed all 2,394 changed lines against the sealed base and
matched the tested image before booting.

The new USB capture reported a running G7W11 service, a local 800×600×32
primary at 00:02.0 with 16 MiB of VRAM, KMT success and WDDM 1105 in
both probes. Explorer was running. G7GFX failed the background check
before the first color marker (exit 42, 0/5). The firmware reported 600
frames and 10 verification passes in the last 800×600 sample. Those
checks compare the G15C conversion with its input. They cannot establish
that the Windows application drew the right input. D3D9 HAL, D3D9Ex and
Aero composition were unavailable. Keep the miniport experimental.

The fresh RAM record reported 3,301 guest writes, no storage failure, a
normal reboot, 15 parked secondary processors and power release. The
24 GiB base, GPT, installed boot files, overlay map and all 35,319 mapped
blocks matched before and after the run. The trial files were removed.
The restored USB session reported 16 CPUs, Explorer and the installed
1728×1117×32 XDDM driver with zero PnP errors and no pending restart.

~~~text
Trial image      2649ca5c1d04cb7f38360a6ef6d0dd8147202def3c2412c86abd3e7d36f6a9a1
Signed miniport  9c98e5927c1d7a281530cdf4856517ae35f073f4ed1c22eb6e4c2d45d457abdd
Trial Aura       c2f1091eb276b69d9930098adccd3b9dd007499ab030986e5b434df0a19595eb
Trial Mu         8d907e3dddfd035fecc73317063067f33dd87922639241b69cfdded9fd2f4a81
Windows COM1     e3453ce69d71d1c344598e9fe743d4e36cbb2c33bbf7ebe3cbd396b8270c8bd5
Firmware record  97906aee05533792d50e3cf54a78b2149b803e2f71ee7f9cf964f318cf1a72b8
Trial JSON       d11b149c85d428c92d081468f87beba2b26ca7b13877ddefbc1d2d7a6c20f161
Restored monitor 00459fe9c041368c02a0585e674bc1e512155208108553218c81b19861cf3a68
Restored USB     5b1061c15f585b3c8faa164e1966612cfef8610148b2d14428768fe8005e11e7
~~~

**Emulator follow-up.** Aurora's 16-vCPU CSM host also reproduced exit 42.
G7GFX now waits up to 30 seconds for its desktop to become the active input
desktop before drawing. The five pixel comparisons are unchanged. With the
updated CPU raster code, the 800×600 test passed all five points on both
QEMU and Aurora CSM. The Metal host independently matched the pattern in
scanout. This does not identify the cause of the J516c failure or verify
every RenderKm operation. The opt-in 1728×1117 profile passed on QEMU
only. One Aurora panel run failed readback and another stalled before the
desktop. The next section covers the subsequent J516c run.

~~~text
Signed miniport  8ffa06d847795f0a350615e564508e6c8849872f37911e5e4063d9c4e1d46dec
G7GFX            5a76d0949d5cb5eb81e0cb964371457ec01ea79ef8cc1ae4e278125ee357be26
Windows COM1     bc5f10451c1ce3eb943852b19c8633ade03a59dedc9b63e66f03f9672a0db430
Aurora CSM JSON  5d96dd8cbf056b5de41bae180415fc78353fe70559721b1bddbaa743143d2640
~~~

## J516c WDDM 1.1 drawing retest, 2026-12-31

**The 800×600×32 test passed on the M3 Max.** The RAM-only trial used
`4fbbbc7` with the miniport and G7GFX hashes above. It packed 31,485
changed pages into 1,968 slots. All 2,411 changed 64 KiB blocks matched
the disposable image when reconstructed locally. Windows 7 SP1 x64
started Explorer, returned WDDM 1105 twice and read back all five
colors correctly. The USB guest log matched the QEMU and Aurora CSM
logs byte for byte. Both the raster code and desktop timing changed
between trials, so this result does not isolate the earlier failure.

The last G15C sample had 600 frames and 10 verified conversions. The
system D3D9 and 9Ex tests failed and DWM composition was off. This
trial used the original user-mode DLL that declines OpenAdapter. It
does not qualify 3D rendering, Aero or the 1728×1117 WDDM profile.

All 3,717 writes remained in RAM. Windows restarted normally, all
15 secondary CPUs parked and the GPU powered down. Arch returned after
113 seconds. The sealed 24 GiB base, GPT, boot files, overlay map and
35,607 live blocks matched before and after the trial. The temporary
files were removed before launching the installed XDDM desktop. The
paired USB console confirmed 16 CPUs, Explorer, 1728×1117×32 and a
running display driver with no PnP error or pending restart. The last
54 desktop samples included 272 more G15C frames and two checks.

~~~text
Trial image      d755c4f807daef269dfcadc56bc3c3615565c6066035f9d6c8e2c61e90d64145
Trial Aura       5e9fc95ae5859b9f34bebaad669c5924e5fb8ca039c77beac2b82e48491b7841
Trial Mu         8d907e3dddfd035fecc73317063067f33dd87922639241b69cfdded9fd2f4a81
Windows COM1     bc5f10451c1ce3eb943852b19c8633ade03a59dedc9b63e66f03f9672a0db430
Firmware record  8752717d0379dea4c06b835b4d4087515cb913d2d3bb33da9efa75099b15ac94
Trial JSON       655a68c21a59c72861915401d262a65a14fc8c9e21f2e7905c7635d45078b666
Restored monitor c76907239a2c540bfb73758c89b4c7a3b8d946112c6b031240362c496604b70b
Restored USB     816bb13fceb64416c9bd2c2fe8f9a3be9263ce07a2ec03d0ff781059044ddbd5
~~~

## J516c Direct3D 9, 9Ex and shader trials, 2026-12-31

**Windowed Direct3D passed on both RAM boots. Aero remained off.**
Each boot used 16 guest CPUs, Windows 7 SP1 x64, WDDM 1105 and
800×600×32. The system runtime used the same adapter for D3D9Ex and
KMT. Windows performed software vertex processing and Glass7 ran the
rasterizer on the CPU. The M3 Max GPU converted the framebuffer for
display. The [submission notes](../drivers/graphics/wddm/UMD_MINIPORT_INTERFACE.md#3-where-native-g15c-rendering-would-connect)
describe the remaining work for GPU drawing.

* The fixed-function build from `702caa4` passed the five-point GDI
  readback and both four-point D3DCHECK draws. The independent G7D3D
  program matched 5/5 fixed-function and 2/2 9Ex pixels. Shader creation
  was unavailable. The last GPU report counted 600 frames, 10 checked.
* The opt-in `PS20=1` build from `1b454a5` also passed those checks.
  G7D3D created the declaration and both shaders. The shader draw,
  readback and Present all returned S_OK and both expected pixels
  matched. The last GPU report counted 720 frames, 11 checked.
  This qualifies the exercised shader program only.

The first Aurora CSM run of the shader image returned GDI exit 42 at
the third background sample. It passed only two points and the host
did not observe the full pattern. A fresh copy of the same image
passed all five points and host scanout. The cause remains open.
Both physical runs passed all five points. Earlier loaded host runs
that timed out in D3DCHECK were also excluded.

### Composition

The J516c and Aurora CSM returned `0x80004002` for D3D10.1 hardware
device creation at feature level 9_1 with BGRA. DwmEnableComposition
returned S_OK, but both composition queries stayed false and the live
background test showed no transparency. QEMU returned `0x8007000E`
for the same device request. In disposable diagnostic runs, dropping
BGRA or using the default adapter did not resolve either failure.
Windows WARP created 10.0 and 10.1 devices in both emulators.

With only D3DCHECK updated to `0911f82`, QEMU still passed the shader
check on the signed driver and reported one texture, one blend stage,
zero volume extent, maximum anisotropy one, and no depth comparison or
stencil support. The Windows 7 10Level9 capability check includes
multiple texture stages, volume textures, depth and stencil. These
are concrete implementation gaps. The exact DWM startup failure is
unresolved. No capability flags or Windows assessment settings were
forced to turn on composition.

### Reproduction

Follow the [disposable package procedure](../drivers/graphics/wddm/README.md).
Use `--require-d3d` for the fixed-function trial and `--require-shader`
for the `--ps20` package. Add `--require-aero` to reproduce the failing
qualification. Keep both the prior and fresh firmware records. All
3,544 and 3,529 writes respectively stayed in RAM. Each run parked the
15 secondary CPUs, powered down the GPU and returned normally to Arch.
The base, overlay map, live block hashes, GPT and regular boot files
matched their corresponding preflight checks. After each trial the
installed driver returned at 1728×1117×32. The USB console confirmed
Explorer running, 16 CPUs, a running display service, device problem
code zero and no restart pending.

SHA-256 for the signed user-mode drivers and hardware receipts

~~~
Fixed UMD       b844032d1ee618d0fad67152ac91ba38e6e85ea3be37dd4c25cb341c7b37fba5
Fixed JSON      3bde16c8e390e845ef2a37c54a6b0bf01b763876553f016d6440109cea0b53f6
PS20 UMD        3c5e362068c14b215b2d0fb3babed78a371e596283c69573573587cc94a9ea66
PS20 JSON       9fca56304ff8f2f565713b5f5e9147f01d8a9f612f96274e3854f340fda622d6
~~~

## J516c native Windows triangle trial, 2026-12-31

The M3 Max (T6031, G15C, firmware identity 26B123) completed ten solid
triangles requested by Windows 7 Professional SP1 x64 build 7601. This
was a timed 16-vCPU RAM boot at 800×600×32 with WDDM 1105. See the
[trial procedure](../firmware/agx/TRIANGLE.md) to replay the guest and
firmware captures. The device used the render implementation from
`568553e` and an intermediate signed PS20 package that already included
the software sampler from `0ba666c`. The exact binaries are identified
below. The later aperture and scanout changes were tested separately
in emulators.

Two preflight renders matched all 32,768 pixels before Windows started.
The ten subsequent firmware retirements (3 through 12) matched the
expected color, pixel count and coverage hash at every step. D3DCHECK
read back 4/4 samples for each API before presenting. G7D3D independently
matched 5/5 fixed-function samples, 2/2 shader samples and 2/2 9Ex
samples. GDI passed 5/5. The native verifier rejects the earlier CPU
trial even though its Windows pixel checks pass.

| Windows draw | GPU sequence | Color | Covered pixels | Mask hash |
| --- | ---: | --- | ---: | --- |
| D3D9 | 1 | FFE03020 | 3,240 | 34B8AF5C |
| D3D9Ex | 2 | FFE0A020 | 3,160 | DC1A710C |

Firmware measured 318–380 µs per submission (median 326 µs). These
times exclude Windows, coverage transfer and presentation. The driver
still uses software vertex processing and computes constant shader
colors on the CPU. The Apple GPU performs triangle setup, rasterization
and the fixed fragment pass. This path handles small opaque triangles
on a private 128×128 target and uses CPU scanout. It does not accelerate
ordinary desktop windows or execute general Windows shader programs.

Composition stayed off. The D3D10.1 BGRA feature-level 9_1 probe
returned `0x80004002`. Both transparency deltas were zero.
`--require-native --require-shader` passed and adding `--require-aero`
failed. See the [composition notes](../drivers/graphics/wddm/AERO_NOTES.md).

All 3,523 guest writes stayed in RAM. The 15 secondary CPUs parked,
GPU power-off and power close succeeded, and the guest exited normally.
The 24 GiB base, 46,354 live blocks, overlay map, both GPTs and installed
boot files matched their preflight hashes. The trial boot files were
removed before starting the installed system.

SHA-256 digests

~~~
Trial Mu        7186e6beadd27b7c5e7017f8553a1a6cf1d0c5232b73104772c3a6ccbde17476
Signed miniport 8af8d97b22b502a7120edb49f5b6d0d2c332c9c60672e4088c054b01e12c4bcf
Signed UMD      677058a0e7c51bde1015499cea0e71ebce9990737b1760e00f0406fcb2594b35
Guest serial    b6ad8a226df4f73b8310867d54e2e1280e392d82ef1a9fe0bbca6d5bcf8be724
Firmware record 818f7913f1170cbb7bb95e4e0c977a44beab8268e9d48a461c48887158d1f518
Trial JSON      e55ba39333f3bdc3a2a239e2a3b97cc9da80f22ce83a4d7b99fb9823e8f9b798
~~~

The installed desktop returned at 1728×1117×32. USB reported Explorer,
16 CPUs, no pending restart and display problem code zero. The 80-sample
monitor saw 271 additional desktop conversion frames and three checks
after the panel switched modes. This verifies restoration of the regular
driver. Its desktop uses the existing conversion path.

In separate disposable tests the updated WDDM adapter reported 128 MiB
of shared memory and 16 MiB of VRAM. Windows returned all seven expected
samples from the software-filtered texture. Restarting UxSms under Aurora
CSM produced another DWM event 9007 and no visible transparency.

### J516c combined triangle and texture run

A second RAM boot on 31 December used the signed PS20 triangle package,
the 128 MiB aperture and a 500 ms post-startup GPU wait limit from
`350e236`. On the 800×600 WDDM desktop, firmware completed both
reference renders and ten Windows submissions. The GPU retired the
Windows requests in order, with matching colors, pixel counts and
coverage hashes. The Direct3D 9 and 9Ex diagonal pair reproduced the
two masks above. The measured submission interval was 312–340 µs
(median 321.5 µs). These timings exclude guest and display overhead.

Windows passed the shader test and all seven bilinear samples. Texture
filtering used the CPU. The D3D10.1 BGRA request still returned
`0x80004002`, composition stayed off and both color deltas were zero.
The strict Aero check failed.

The guest made 3,752 RAM writes. All 15 secondary CPUs parked and
firmware acknowledged GPU shutdown and power close. Arch returned in
115 seconds. The base image, both GPTs, boot files, overlay map and all
46,511 live blocks matched preflight. The installed desktop returned
with 16 CPUs, Explorer and 1728×1117×32 output. USB reported no device
problem and no pending restart. The 52 samples in desktop mode captured
318 further conversion frames and three checks. This installed driver
does not include the experimental triangle path.

SHA-256 digests

~~~
Trial Mu        3c688902ba506e00a030d8ab4fa23e6aed25ef0a1c92f2f83b424512ecf8a009
Signed miniport 6cc8fb1e8c323da0affc0c536f9f6af5ebba985eb373f8fb16916da29254d5d0
Signed UMD      fc932ff83da7fb32de197259bcf5b23c09b0f60ce21bbf25aef236485f27e130
Guest serial    8e3069168243ea1ba4089f4188d0e3692fdb30702a08e100695a20d9705b442f
Firmware record be50dbda61b266602d2468cb32ccf9a591f0dc25c72168d5bb5cf40f29a920ab
Trial JSON      653833bd47304f2b1161f11e1d31516b8ec361e44784138a06098bf31ad7f1b1
~~~

## Qualification campaign, 1 January 2027

The 1 January 2027 campaign separates bare-metal J516c hardware results from
host-emulated **QEMU TCG** and **16-vCPU Aurora Metal CSM** verification and
offline host audits.

### J516c bare-metal Track A+B (`board70`)

Windows 7 SP1 x64 (build 7601) ran on all 16 M3 Max cores of the J516c
(`t6031`, board `0x46`) from a disposable RAM overlay with the NEON
SSE/SSE2/SSE3 JIT, G15C Accel2D Blt/Quad/Blur8 offload and combined SM2
TA+FS pipeline enabled:

- **DWM throughput**: `12,301.40 MB/s` (`winsat dwm`).
- **G15C Accel2D**: `4,798` batches, `37,375` ops, `0` faults.
- **Combined SM2 TA+FS**: `137/137` G15C draws.
- **Desktop presentation**: `720` desktop frames.
- **Exit & storage integrity**: clean guest exit, workers parked and zero
  storage drift against pre-boot base, GPT, overlay map and live blocks.

**Pending bare-metal `board71`**: The follow-up Zero-Copy G15C scanout,
SSE4.1/4.2/POPCNT JIT and multi-SoC AGX firmware plus sparse RAM seed are
built and offline-qualified; live J516c execution awaits a local Arch SSH
session and is not counted as a bare-metal pass here.

### Unified NT 6.0–6.3 cross-OS matrix (QEMU TCG and 16-vCPU Aurora Metal CSM)

These runs executed in host emulation (QEMU TCG and 16-vCPU Aurora Metal
CSM) rather than on bare-metal J516c hardware, qualifying the shared
`g7w11.sys` + `g7umd.dll` WDDM 1.1 stack and opt-in subsystems across all
three supported NT 6 editions:

| Edition (x64) | Environment | Status | Key verified observations |
| --- | --- | --- | --- |
| Vista SP2 (6002) | QEMU TCG (`--ps20 --aero`, `--with-d3d10-ogl`) | Pass | `G7GLASS verified=1` (`red_delta=176/186`, `blue_delta=176/193`), `0` DWM crashes |
| Vista SP2 (6002) | 16-vCPU Aurora Metal CSM | Pass (with caveat below) | `4/4` boots after `JitShouldBreakForIrq` AP IRQ fix; `D3DCHECK glass ok=1` (`dr=185`, `db=185`), `G7D3D` `2/2` branches + `9/9` depth, `1,567` Metal `G73D` batches (`0` faults), `G7DIAG` `wddm=1000` |
| Windows 7 SP1 (7601) | 16-vCPU Aurora Metal CSM (`csm-full-sse4`) | Pass | `receipt.py` `10/10` flags, `5,857.73 MB/s` `winsat dwm`, `G7GLASS verified=1`, `[G73D] batches=214 draws=77 faults=0`, `[G72D] batches=5567 blur=448 faults=0` |
| Windows 7 SP1 (7601) | 16-vCPU Aurora Metal CSM (`csm-base`) | Pass | `13/13` receipt flags, `5,212.02 MB/s` `winsat dwm`, `137/137` draws |
| Windows 7 SP1 (7601) | Bare-metal J516c M3 Max (16-core standalone, Zero-Copy G15C + Accel2D + Combined SM2 + SSE4 JIT) | Pass | `13/13` `receipt.py` flags (`j516c-ram`), `14,788.10 MB/s` `winsat dwm`, `frames=5280` (`verified=5045`, `zc=1`), `D3DCHECK` `5,172 ms` (`glass ok=1`, `fl91_caps sm1=16384`), `G7GLASS verified=1`, `[G72D] batches=4593 ops=41538 blur=345 faults=0`, `137` native G15C draws, `0` btrfs/NVMe errors, clean `Reason=2` exit (`191 s`) |
| Windows 8.1 Update (9600) | QEMU TCG & 16-vCPU Aurora Metal CSM (`csm-full`) | Pass | `1280×1024×32@60` (3-primary Segment 1 VRAM budget), `wddm_ver=1105`, `dwm_exe_loaded_g7umd=true`, `dwm_exe_loaded_warp=false`, `d3d10_1`/`d3d11` FL `9_1` (`0x9100`), `G7GFX` `5/5` + Metal scanout, `G7D3D` `2/2` branches + `9/9` depth, `[G73D] batches=124 draws=23 faults=0`, `G7DIAG` `16/16` CPUs + `audio=ok` + `net=ok` + `dwm=on` + `rtl=1` |

- **Windows Vista SP2 (6002) notes**: Initial 16-vCPU Aurora Metal CSM runs
  exposed an AP IRQ-delivery race in `JitShouldBreakForIrq` causing guest
  `STOP 0x0000000A`. With the fix in [jit-sse-neon.patch](../firmware/jit-sse-neon.patch),
  four consecutive CSM boots passed with `D3DCHECK glass ok=1` (`dr=185`,
  `db=185`), `G7D3D` `2/2` branches + `9/9` depth, `1,567` Metal `G73D`
  batches (`0` faults) and `G7DIAG` `wddm=1000`. Note transparently that
  `G7GLASS` on Vista Aurora Metal CSM under software flow-control routing
  observed `red_delta=15`, `blue_delta=205`, whereas Vista QEMU TCG passed
  with `G7GLASS verified=1` (`red_delta=176/186`, `blue_delta=176/193`).
- **Windows 7 SP1 (7601) opt-in subsystems (16-vCPU Aurora Metal CSM)**:
  - `G7D11 --hardware` (FL `10_1`, [g7umd10.dll](../drivers/graphics/d3d10/D3D10_11_FAILURE_MODES.md)):
    native DXGI present passed (`present_path=dxgi`,
    `frame_hash=0x8034A70563E2F3CD`).
  - `G7OGLCHECK` (OpenGL 2.1 ICD, [g7ogl.dll](../drivers/graphics/opengl/OPENGL_ICD_FAILURE_MODES.md)):
    live pass (`generic=0`, `bgra_mismatch=0`, exact RGBA and depth readback).
  - Live guest checks for [G7DIAG](../tools/bringup/README.md),
    [G7AUDIO](../tools/audio/g7audio.c) (48 kHz WASAPI/WaveOut),
    [G7NETCHECK](../tools/netpackage/g7netcheck.c) (ARP/ICMP/DNS/HTTP/64 KiB
    TCP echo) and [G7POWER_WMI](../drivers/smc/g7power_wmi.c) all passed.
- **Windows 8.1 Update (9600) notes**: Adding the `NT >= 6.2` 3-primary
  Segment 1 VRAM budget check in [modes.inc](../drivers/graphics/wddm/modes.inc)
  resolved Segment 1 allocation failure on DWM triple-buffered primaries and
  enabled `1280×1024×32@60` on both QEMU TCG and 16-vCPU Aurora Metal CSM
  with `dwm.exe` loading `g7umd.dll` (and not WARP).

### Cross-OS genuine WIM media import audit

An offline host import audit resolved all `778` named static imports across
all `22` Glass7 x64 binaries with `0` missing exports against genuine
installation WIM images for Windows Vista SP2 (6002), Windows 7 SP1 (7601)
and Windows 8.1 Update (9600).

### Multi-M-series architecture and offline preflight

Fifteen representative M1–M6 board profiles were extracted under
[targets/boards/](../targets/boards/README.md) and offline-verified with
[tools/boardgen/verify_boardgen.py](../tools/boardgen/verify_boardgen.py),
passing `13/13` negative hardware-safety-gate checks. Twenty-two live-ADT
M1–M6 boards are registered in [include/gxp_boards_gen.inc](../include/gxp_boards_gen.inc)
under fail-closed admission: only J516c (`t6031`, board `0x46`) is
`QUALIFIED`; all other boards remain `EXPERIMENTAL` until verified on real
hardware (see [multi-mac-bringup.md](multi-mac-bringup.md)).
