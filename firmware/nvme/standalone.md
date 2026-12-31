# J516c standalone Glass7

The Mac starts Arch normally. From Arch, connect the charger, save open work
and run `sudo glass7 --check` to check the installation. Run `sudo glass7` to
restart into Windows once. The next restart returns to Arch. No second Mac,
USB disk, proxy, Wi-Fi profile or network connection is required. The local
guard requires AC, valid sensors and battery reserve during the session.
Keep power connected. Use Windows Shut down or Restart so NTFS can flush.
A guard stop or forced reset can still lose work held in Windows caches.

## Storage and recovery

The monitor owns the controller. Windows sees a 24 GiB virtual IDE disk.
The paired Mu profile refuses the ordinary USB channel. It requests 64 KiB
lines of the single image, checks completion and keeps a clean read cache.
A failed disk operation stops the session. IDE reports transfer errors to
Windows. The base image uses the [same binding](README.md) as the read-only
profile. No partition resize, Windows ESP change or Apple boot object
replacement is part of a launch.

| Offset from the start of the 32 GiB Glass7 partition | Contents |
| --- | --- |
| 0 | Original seal |
| 1 MiB | Original 24 GiB image |
| 24 GiB + 1 MiB | Reserved for private trial diagnostics |
| 24 GiB + 2 MiB | Two 4 MiB map banks |
| 24 GiB + 10 MiB | 130,912 data slots, each 64 KiB |

Each map page covers 384 consecutive image lines. A slot number of zero
selects the base. Each overwrite allocates a fresh slot, writes the complete
line and flushes it. Only then does the monitor publish and flush the next
generation of that page in the other bank. It releases the old slot after
the second flush. Acknowledgement is per line. This does not make a
multi-line write atomic. Startup picks the newest valid copy of each page,
checking its seal, index and SHA-256. Duplicate and out-of-range slots stop
the mount. Data lines carry a 32-bit checksum for incidental corruption.

One slot is held back for relocation. At most 130,911 distinct lines can be
modified, just under 8 GiB. This limit is independent of free space in NTFS.
Run `sudo glass7 --check` from Arch to see the remaining capacity for new
blocks. Deleting files in Windows does not give back overlay slots. Use this for
bring-up. Keep independent backups of anything you need. For recovery,
preserve the entire partition including both banks and data slots.
Regenerating the maps loses the saved changes. The original read-only
profile shows the unmodified base only.

## Build outside the repositories

Use the pinned, private [Mu export](../../docs/j516c.md) and a fresh build
tree. Apply only the following standalone overlay to the CSM application.
Keep all five ANS options and wireless off. Only the monitor accesses NVMe.
Use the release and power options from the hardware record. All paths in
these commands are absolute except sources under the Glass7 root.

~~~sh
python3.12 -B firmware/prepare.py --source "$MU_EXPORT" --out "$LAB/standalone" \
  --persistent --smp-jit --cpus 16
cp -R "$MU_EXPORT/Silicon/." "$MU_BUILD/Silicon/"
cp -R "$LAB/standalone/overlay/." "$MU_BUILD/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/"
(cd "$MU_BUILD" && Tools/mu-build j516c --with csm --without storage --without wireless)
python3.12 -B firmware/nvme/pair.py --manifest "$MANIFEST" --source "$MU_EXPORT" \
  --build-tree "$MU_BUILD" --trackpad "$TRACKPAD" --out "$LAB/g7_payload.h"
~~~

Start with a private export of the public Aura version and the power,
SError and trackpad changes from the [NVMe recipe](README.md). Apply the
patches below in order. Keep the generated headers private. One contains
the actual trackpad firmware. The other binds the original image to this
machine's partition layout.

~~~sh
git -C "$AURA" apply "$PWD/firmware/nvme/aura-nvme.patch"
git -C "$AURA" apply "$PWD/firmware/nvme/aura-standalone.patch"
git -C "$AURA" apply "$PWD/firmware/nvme/aura-native-display.patch"
git -C "$AURA" apply "$PWD/firmware/nvme/aura-j516c-cooling.patch"
cp firmware/nvme/hv_g7_*.inc "$LAB/binding/g7_private.h" "$LAB/g7_payload.h" "$AURA/src/hv/windows/"
(cd "$AURA" && gmake WINDOWS=1 RELEASE=1 CSM_SMC=1 CSM_BOOST=1 ESP_STAGE2=1 CHAINLOADING=1 build/aura.bin)
cp "$AURA/build/aura.bin" "$LAB/aura.bin"
printf 'winmu=%s;Glass7/mu.fd\n' "$ARCH_ESP_PARTUUID" >>"$LAB/aura.bin"
~~~

The native display patch selects the direct panel path. The paired CSM supports
both the native 30-bit GOP pixel mask and 32-bit BGRA. It converts changed
rows itself. Omit both the display and cooling patches to reproduce the build
used by the [two persistent boot tests](../../docs/hardware.md#windows-7-persistent-standalone-boots-on-j516c-31-december-2026).
This display choice is independent of CPU shadow paging.

On AC, the J516c cooling patch requests fan spin-up earlier and keeps the
fans running until the chip stays at or below 59 °C for 20 seconds. The fans
can be loud for longer. The scheduler still requires measured fan speed
before increasing its worker budget. Omit only the cooling patch to repeat
the [original Explorer timing run](../../docs/hardware.md#explorer-launches-on-j516c).

For a fresh, verified slice only, `overlay.py --seal "$LAB/binding/seal.bin" --out "$LAB/map.bin"`
creates an empty 8 MiB map file. Provision it once at the map offset after
confirming the tail is unused. The tool never writes a device. Never apply
an empty map to an already used overlay.

## Arch integration

This launcher targets the tested Arch ESP on partition 6, the Glass7 slice
on partition 14 and an installed Aura Stage 1 supporting `aura-try`. Keep
the existing Arch loader intact. The two new files on that ESP are
`Glass7/aura.bin` and `Glass7/mu.fd`. Use the exact FD from the paired
manifest. Install the provided `glass7` command under /usr/local/bin as
root. Its root-owned checks are the SHA-256 manifest for those two relative
paths in /etc/glass7.sha256 and the hex SHA-256 of the concatenated
11-sector GPT snapshot and 4096-byte seal in /etc/glass7.binding. Verify
those against the private records before enabling a launch. The command
refuses a pending trial, unexpected ESP, changed binding or other default.

For a bounded qualification build add `--trial-capture` to the pairing tool
and append a `wintrial=600` line before the winmu line. This records a
summary and the last 64 KiB of guest serial output privately in the reserved
area on exit. A timed trial can interrupt NTFS. Use disposable data.
Regular sessions omit both options. The menu in Apple's startup picker is
unchanged.

## Measure CPU states and scheduling pauses

The optional diagnostic measures the running guest. A boot command
readback by itself cannot prove that the cluster stayed at that state.

Use a disposable test image. Add `--trial-timing` to both the preparation
and pairing commands above, and `--trial-capture` to pairing. After copying
the monitor includes and before compiling Aura, run the following command
from the Glass7 root. Use the bounded trial option above.

~~~sh
git -C "$AURA" apply "$PWD/firmware/nvme/aura-j516c-dvfs.patch"
~~~

The monitor samples all three J516c clusters before guest entry and at
power polls, even when a temperature reading fails. After the boot sample
it records at most one runtime sample per second. It reads the command
on both sides of the status register read. A busy or changing request
counts as unstable. These reads
do not set voltages, clocks or thermal policy. The first 512 bytes of the
existing receipt hold the summary and the rest of that 4 KiB block holds
up to 448 timestamped samples. Keep the [receipt](#check-two-real-boots)
private and decode it locally.

~~~sh
python3.12 -B firmware/nvme/trial_timing.py "$LAB/boot1.bin" --previous "$LAB/preboot.bin" > "$LAB/timing.json"
~~~

Save the same 128 KiB region before arming the boot as `preboot.bin`.
A failed exit can leave the previous successful receipt on disk.
The comparison rejects an unchanged header or serial region. Omit
`--previous` for historical files without a matching pre-boot copy.

Compare the command, current and target state distributions separately.
T6031 uses the T8112 status layout. The J516c boot commands are P5 for
ECPU0 and P14 for PCPU0 and PCPU1. The corresponding operating points
are 2.484 and 3.516 GHz. Status samples can expose a lower operating
state between requests. They cannot measure cycle rate or prove the
clock stayed constant between samples. The decoder flags unmapped fields
outside P1–P6 for ECPU0 or P2–P21 for either performance cluster. The
performance cluster's P1 is a placeholder. A difference between current
and target can indicate a transition. Treat these readings and unstable
samples as inconclusive. The decoder rejects dropped samples.

Mu emits cumulative `G7TIME` counters at the existing five-second
interval. The decoder takes differences between the first and last
complete reports retained in the UART ring. Compare `requested_mean_us`
with `elapsed_mean_us` for the same armed waits. The count of overruns
of at least 1 ms uses that interval. The maximum pause and maximum
overrun cover the session through the last report. Disk time excludes nested power
polls. A late grant spans at least two 500 µs scheduler windows and can
include a cooling pause. The remaining time includes guest idle time,
interrupts and translation. Regular builds omit the DVFS patch and
`--trial-capture`. The status profile below reuses the timing counters.

## USB diagnostics and cooling on J516c

Use a fresh private build of both halves for each profile. The rear left
USB-C controller is reserved for Aura and hidden from Mu. Connect its
secondary CDC port to a trusted host. No Ethernet or USB proxy is needed.
Keep the existing power and cooling patches. After copying the includes
in the standalone recipe, apply the additional Aura patches in table order
before compiling. Give the same feature flags to prepare.py and pair.py.
Only pair.py takes `--trial-capture`.

| Profile | Shared flags | Extra Aura patches in order |
| --- | --- | --- |
| Disposable COM1 | `--trial-timing --trial-console` | `aura-j516c-dvfs.patch`, `aura-console.patch` |
| Adaptive COM1 | previous flags plus `--adaptive-cooling` | `aura-thermal-trial.patch`, `aura-j516c-dvfs.patch`, `aura-console.patch` |
| G15C desktop trial | Adaptive COM1 plus `--agx-present "$GLASS" "$SHADERS"` | Adaptive COM1 patches then `aura-agx-present.patch` |
| Installed status | `--trial-timing --live-status` | `aura-thermal-trial.patch`, `aura-live-status.patch` |
| Paired USB maintenance | Installed status plus `--live-control` | Installed status patches then `aura-live-control.patch` |
| Installed G15C presentation | Installed status plus `--adaptive-cooling --agx-present "$GLASS" "$SHADERS"` | Installed status patches then `aura-agx-present.patch` |

The default cooling floor remains 2 ms. With `--adaptive-cooling` the
[thermal policy](#thermal-policy) can reduce it to 1 ms. Use the same
Aura patches for adaptive installed status as for installed status.

The earlier zero-floor experiment [lost the console during a repeat launch](../../docs/hardware.md#j516c-console-and-timing-probes-on-31-december-2026).
The EFI tick experiment (`--fine-timer`) is independent and remains off
unless requested.

For a Windows disk prepared with boot-start PIIX IDE drivers, add
`--ide-only` on both sides to keep the HDD on primary IDE and remove
the duplicate AHCI path. Verify the disposable guest's `storage` response
reports `disk0=1 disk1=0 cdrom0=0` before using this topology with the
installed disk. Do not switch an AHCI-only Windows installation to IDE.

For the 16-CPU scheduling experiment, add `--worker-wake` to both
commands. The boot CPU redistributes the unused portion of a 500 µs
window to idle workers. The worker charges execution time against its
grant, so a wakeup during a window can run immediately. The aggregate
grant remains limited by the existing power policy.

Persistent builds assemble fragmented DMA reads in the channel buffer
and check the results of the guest memory transfers. A write matching
a clean, correctly tagged cache line needs no new commit. All changed
data still uses synchronous publication. Disk requests continue to
sample power while the device lock is held. Only the normal input poll
can sleep for cooling.

Add `--fast-display` to both commands to use NEON for native framebuffer
updates. This retains the CPU display path. For GPU development see the
[separate presentation experiment](../agx/present/README.md).

### Disposable COM1

Prepare the [console image](../../tools/console/README.md). Pair with
`--trial-capture` and use a bounded boot. Generate the private RAM seed
from two read-only files and the seal that was read back after provisioning.
Keep the header with the private firmware. It contains Windows disk sectors.

~~~sh
python3.12 -B firmware/nvme/bench_seed.py --base "$IMAGE" --bench "$BENCH" \
  --seal "$LAB/seal.bin" --out "$AURA/src/hv/windows/g7_bench.h"
~~~

The monitor overlays the immutable base with the seed and up to 4096 RAM
lines. It cannot use either persistent map bank. The only NVMe writes on
this path are the private trial receipt. Look for `G7RAM1` in that record.
Verify its final flag, the power close, all 15 parked APs and the pre/post
hashes of the base, maps and live blocks. Keep the receipt private.

~~~sh
python3.12 -B tools/console/g7console.py --device "$CDC" ping status
# Wait for shell=1 and folder=0 before timing a launch.
python3.12 -B tools/console/g7console.py --device "$CDC" load folder status
python3.12 -B tools/console/g7console.py --device "$CDC" done
~~~

A busy reply means no launch was attempted. Check the desktop again.
After a timeout, inspect status before deciding whether to retry. A missing
reply alone cannot tell whether Explorer was launched.

### Installed status

Omit the seed, trial deadline and receipt capture. By default this profile keeps the
normal persistent disk and sends numeric samples only. A disconnected
reader does not need to acknowledge a sample. No COM1 requests, text from
the guest, keystrokes, shell access or raw screen contents cross this link.
The counters show instruction progress and the last presented dimensions.
They cannot establish that Explorer is responsive.

~~~sh
python3.12 -B tools/console/g7console.py --device "$CDC" --monitor 30
~~~

`hot` and `pack` are tenths of a degree Celsius and fan speeds are RPM.
`cores=1` means all 16 core readings were valid. It is a quality flag.
The host estimates millions of guest instructions per second from the
interval between replies. A slow reader can distort that estimate.

To add [paired Windows maintenance](../../tools/console/README.md#installed-usb-maintenance),
use the paired USB row. For G15C with maintenance, include both sets
of flags and apply `aura-live-control.patch` between the status and
AGX patches. This opt-in profile also transports COM1 requests and
authenticated replies on CDC. Use one reader at a time. The Windows
helper and its private key must already be installed for control.

### Installed G15C presentation

Qualify the [combined XDDM and GPU test](../agx/present/#repeating-the-combined-xddm-and-g15c-test)
with a disposable image first. Keep the same pinned GPU sources, shader
bundle, board, display mode and matching 16-CPU Mu export. Start again
from a clean standalone build for the installed profile. Apply the
installed G15C row above and pass the same flags to preparation and
pairing. Preserve the working storage controller selection. In particular,
keep `--ide-only` on a guest provisioned for PIIX IDE.

Keep a verified backup of the current Glass7 partition, launcher and
paired firmware before switching. The new firmware uses the existing
bound storage and its normal copy-on-write overlay. No Windows image,
registry change or new certificate is required for this switch. Omit
`wintrial`, the disposable COM1 console, DVFS recording, guest seeds and all trial capture
patches. The timer policy is checked before mapping and again when the
storage backend starts. GPU admission still requires the paired Mu hash,
the seven validated firmware regions and a successful private dispatch.
An unavailable GPU leaves the CPU presenter in service.

Replace the pair and its launcher hashes together while in Arch. Leave
Arch as the default and check `sudo glass7 --check` before a one-shot
boot. To roll back presentation, return to Arch with Windows Restart,
verify the saved hashes and restore the previous pair and its matching
launcher manifest. Preserve the current Windows data and disk binding.

Capture the second CDC interface from boot through desktop activity.
The cable and monitor are optional for ordinary use.

~~~sh
python3.12 -B tools/console/g7console.py --device "$CDC" --monitor 110 > "$LAB/boot.jsonl"
python3.12 -B firmware/agx/present/verify_installed.py "$LAB/boot.jsonl" \
    --mode 1728 1117 > "$LAB/installed-gpu.json"
~~~

`G7MON2` extends the numeric status record with `gpu` (0 for CPU or
startup, 1 for active GPU presentation, 2 for an aborted presenter),
`frames` (completed GPU frames copied to the panel) and `checked`
(frames with extended checks). A motionless desktop may skip frames.
The verifier requires a fresh checked transition from the startup mode
and continued presentation, guest execution and committed writes at the
saved resolution. Capture the firmware hashes alongside the result.
These counters cannot establish Explorer responsiveness or guest 3D support.

### Thermal policy

The T6031 sensor list includes Aurora Linux's CPU and die probes alongside
the existing power and graphics probes. See
[the board description](https://github.com/aurora-silicon/linux/blob/main/arch/arm64/boot/dts/apple/t6031-aurora.dtsi)
and [fan control](https://github.com/aurora-silicon/linux/blob/main/drivers/hwmon/macsmc-hwmon.c).
The J516c restore device trees in builds 25G76 and 26A428 contain a 12 ms
CLPC thermal interval. The adaptive Glass7 build polls the SMC every
1.05 seconds. The firmware and Linux temperature limits cannot be copied
directly into this loop.

The adaptive profile lowers the minimum wait from 2 ms to 1 ms after
two consecutive samples below 72 °C with all 16 core readings, AC, at
least 20% battery, a pack below 38 °C, confirmed boost and both fans
at or above 4500 RPM. At 75 °C, on loss of eligibility or with stale
data, the 2 ms minimum returns. The hotter delay tiers, emergency exits
and AP budgets still apply.
Check `G7THERM` transitions, the timer period on entry and exit and the
count of short waits before interpreting results.

## Check two real boots

Use the offline Windows 7 SP1 x64 desktop image and its existing lab startup
task. On a *new disposable copy*, have the task run the CPU and shell checks
from the [desktop lab](../../docs/j516c.md#processor-and-display-checks).
In the same working directory, after those checks, use the following
sequence. Supply the lab's existing COM1 output routine. Confirm that
neither marker is already present. Keep the receipt and serial text private.

~~~bat
if exist G7DONE.OK exit /b 0
if exist G7FIRST.TXT goto second
set "value=%RANDOM%-%RANDOM%-%RANDOM%-%RANDOM%"
>G7FIRST.TXT echo %value%
if errorlevel 1 exit /b 69
call :com1 "[G7LOCAL] wrote=%value%"
goto finish
:second
set "value="
set /p "value="<G7FIRST.TXT
if not defined value exit /b 70
call :com1 "[G7LOCAL] restored=%value%"
>G7DONE.OK echo Completed
:finish
G7CTL.EXE stop
call :com1 "[G7LOCAL] returning"
shutdown.exe /r /t 2
~~~

Run `sudo glass7` twice from Arch with a timed pair. After **each** Windows
restart, confirm the marker was spent, the default is unchanged, manual fan
control was released and Arch started on all 16 CPUs. Save the receipt
before the next trial overwrites it. Run this from a private directory on
the bound J516c, changing the output name on the second read.

~~~sh
umask 077
sudo dd if=/dev/nvme0n1p14 bs=64K skip=393232 count=2 iflag=direct status=none > boot1.bin
sha256sum boot1.bin
~~~

The first 4 KiB contain the summary. Require `final=1 failed=0 opened=0
mtp=1`, nonzero reads, writes and overlay hits, and the same mapped line
count at the end of boot one and start of boot two. For instrumented pairs,
`read_us` and `write_us` sum time inside the monitor's block handler,
including both flushes on a write. The last 64 KiB contain the guest log.
Require the exact same nonempty value after `wrote=` and `restored=`,
the Windows shell on build 7601, verified work on all 16 cores, SMC
acknowledgement and all 15 workers parked. Compare independent full hashes
of the base image, the GPT snapshot and original EFI boot files before
and after the test. Keep only the regular pair installed for daily use.

## Offline update planning

The planner accepts files only. Start with an independent backup of the
whole Glass7 partition, the boot pair and the launcher manifest. Check
their hashes. Use a powered-off disk. Reconstruct its 24 GiB logical image
from the original sealed base and the newest valid page of each map pair.
For each nonzero entry, verify the first four bytes of SHA-256 of its
64 KiB slot, then substitute that slot for the logical line. Compute the
live digest by feeding SHA-256 a little-endian pair of 32-bit integers
(zero-based line number and one-based slot) followed by the complete
line, in ascending logical line order. Use the same snapshot for the
8 MiB maps file and the original image. Apply the guest changes to a
separate clone and shut Windows down cleanly before planning.

~~~sh
python3.12 -B firmware/nvme/overlay_update.py --base "$SEALED_IMAGE" \
    --before "$SNAPSHOT" --after "$UPDATED_CLONE" --seal "$BINDING/seal.bin" \
    --maps "$SNAPSHOT_MAPS" --live-sha256 "$LIVE_SHA256" --out "$PRIVATE/plan"
~~~

The output has a contiguous run of new slots in `lines.bin`, the proposed
pair of banks in `maps.bin`, and the hashes and one-based starting slot in
`plan.json`. The tool leaves the sealed image and current slots intact.
It rejects a different base, a bad line, ambiguous generations, a change
to the boot line or insufficient contiguous tail space.

Rehearse against a separate full backup copy. Exclude launchers and
writers. Reject a changed board, GPT, seal, input map or logical image.
Verify that every changed slot is free and every revised page is inactive
and advances exactly one generation. Flush and verify new data before
publishing changed pages. Flush again and reconstruct the entire logical
image independently. Its SHA-256 must match the powered-off updated clone.
A multi-page change is not atomic. On interruption, keep Windows stopped
and recover from the backup. Never write a blank map or rely on a saved
map alone once the guest has resumed writing.
