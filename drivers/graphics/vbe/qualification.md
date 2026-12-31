# Display driver qualification plan

Start with a disposable Windows 7 SP1 x64 desktop. Keep the base read-only,
the test VM isolated and the certificate local. Never use a physical disk.
Record the source, guest, adapter, CPU count, package hashes and serial output.

* A catalog may stage even if the inbox VGA driver wins selection, a file is
  missing, or the driver fails signature or import checks after restart.
  Require the active primary display key to name G7DISP and the PCI device to
  use G7VBE. Check the service and probe again after a real reboot.
* A primary device can fall back to VgaSave or Safe Mode. Do not accept a
  visible desktop, a successful copy or an enumerated mode alone.
* The port interface, framebuffer size and pixel layout may differ between
  QEMU and AuroraCsm. Exercise both, independently. Check the live mode, GDI
  color readback and restoration with G7GFX. Cross-check visible scanout with
  the host's in-memory Metal readback. Keep only counts and digests.
* Reject invalid modes, oversized pitches or mappings, failed readback and
  mismatched device IDs. A failed modeset must leave a usable screen.
  Exercise repeated changes to catch stale mappings and leaks.
* A failed install or boot must not loop. Discard the clone and retain the
  working inbox driver and base image. Never install this XDDM stack on 8.1.
* A CPU-rendered GDI pass says nothing about Aero, Direct3D, native AGX
  command submission or physical panel behavior.
* A user-backed DIB can fault during a kernel copy. Defer such transfers to
  GDI. The overlapping-copy test covers the screen, not arbitrary DIBs.
* A reset can change the DISPI ID. Ordinary desktop qualification does
  not exercise sleep, hibernation or a BIOS reset during a live session.

## Repeating the Windows 7 test

Run from the Glass7 root with Python 3.12, MinGW-w64, OpenSSL 3 or later,
osslsigncode and QEMU installed. Use an English-language lab guest for
the service check. Set `G7NTFS_BIN` to the staging tool, `WIN7_RAW` to
the private image and `MU_EXPORT` to the pinned Mu source export.
The stock image must be a powered-off read-only raw Windows 7 Professional
SP1 x64 lab desktop with the elevated auto-logon hook described in
[staging](../../../tools/stage/README.md). It must have no existing RUN.CMD
or G7LAB payload. Keep the guest offline and discard the clone afterwards.

~~~sh
set -eu
umask 077
lab=$(mktemp -d)
make vbe-x64
python3.12 -B drivers/graphics/vbe/package.py --out "$lab/pkg"
printf 'Win7 disposable test only\r\n' > "$lab/pkg/disposable.nt6"
python3.12 -B tools/stage/stage.py --backend "$G7NTFS_BIN" \
  --require-readonly-source --require-windows --source "$WIN7_RAW" \
  --run-cmd "$lab/pkg/qualify.cmd" --drivers-dir "$lab/pkg" \
  --drivers-subdir G7LAB --output "$lab/install.raw" --writable-output \
  --receipt "$lab/stage.json"
~~~

The command uses a short-lived self-signed test certificate. Only the
public certificate and signatures leave the temporary signing directory.
The guest pins its thumbprint, installs it in the guest test stores and
enables guest test signing. This lab path targets the original 7601 image
and uses legacy SHA-1 signatures. Never import this certificate on the host.

The first two boots prepare the disposable image. The first enables test
mode and the second runs PnP installation. Each ends on a guest restart.
Check both serial logs. Stop on any failed stage. A fresh clone is the
rollback path.

~~~sh
for phase in trust install; do
  qemu-system-x86_64 -no-user-config -machine pc,accel=tcg,usb=off \
    -cpu Westmere -smp 2 -m 2048 -rtc base=utc -vga std -display none \
    -nic none -parallel none -monitor none -no-reboot \
    -serial "file:$lab/$phase.log" \
    -drive "file=$lab/install.raw,format=raw,if=ide,index=0"
  grep -F "[G7VBE] stage=$phase" "$lab/$phase.log"
  grep -F 'GLASS7_RUN_END RC=0' "$lab/$phase.log"
done
chmod 400 "$lab/install.raw"
python3.12 -B tools/console/qualify.py --vbe --image "$lab/install.raw" \
  --cpus 2 --out "$lab/qemu"
~~~

On an Apple silicon Mac, build the host harness with the pinned Mu export
used by Glass7. Each verification boot starts from the same immutable
image. The harness checks the image hash before and after each run.

~~~sh
python3.12 -B tools/console/build_host.py --source "$MU_EXPORT" --out "$lab/host"
python3.12 -B tools/console/qualify.py --vbe --image "$lab/install.raw" \
  --cpus 2 --bench "$lab/host/bench" --out "$lab/csm"
python3.12 -B tools/console/qualify.py --vbe --image "$lab/install.raw" \
  --cpus 16 --bench "$lab/host/bench" --out "$lab/csm16"
~~~

The logon hook issues a dry run before making any live changes. It waits
for Windows to accept a display change for up to 16 attempts with two
seconds between attempts. A live failure stops the test immediately.
The required 32-bit modes are 1280×800, 1728×1117 and 1920×1080.
The middle mode is half the J516c panel's width and height.

Retain each receipt.json, the package manifest and the stage receipt
privately. Each CSM run requires the GDI window's color markers in
the framebuffer and a full Metal output comparison for each live mode.
The guest checks five pixels and moves a marker through four overlapping
copies before restoring the previous display mode. All drawing is confined
to its test window. COM logs and disk images can contain guest identifiers.
