# Glass7 WDDM 1.1 lab driver

This experimental x64 miniport targets a disposable Windows 7 SP1 guest
(build 7601) with the Aurora CSM VGA device at 00:02.0. Keep the installed
desktop on its existing driver. The PCI ID is shared with other virtual VGA
devices and alone does not identify the interrupt extension.

The adapter drives one fixed 32-bit display at a nominal 60 Hz. The
default build uses 800×600. The optional J516c profile uses 1728×1117. It uses a
16 MiB linear VRAM BAR, a 32 MiB aperture backed by locked guest pages,
synchronous software paging, and a CPU blitter. The [GDI raster operations](RASTER_FAILURE_MODES.md)
cover one-to-one blits, fills, color keys and alpha blending. The guest programs DISPI.
With the G15C presentation profile, the Mac GPU converts and scales the
resulting framebuffer. The Windows 3D entry point returns D3DERR_NOTAVAILABLE.
There is no D3D9 HAL, D3D9Ex device, DWM composition or Aero Glass yet.
The existing NT6 desktop bundle does not include this driver.

## Failure modes and acceptance criteria

* PnP can accept an INF but fall back to VGA, leave Code 43, or have no
  IRQ. Require the G7W11 service running, the expected active primary PCI
  address and VRAM, and successful KMT adapter open on the local desktop.
* VidPn failures, invalid strides, a missing paging operation or stale DMA
  offsets can leave a blank screen or stop the guest. Boot twice. Check
  Explorer and read back five distinct points from a window at the live
  resolution. Check presentation separately on the emulator or J516c.
* A prerelease or 1.0 driver can boot successfully. Require both probes to
  report exactly 1105 and a clean guest exit. Neither the version nor the
  pixel probe proves that Windows submitted every RenderKm opcode. Keep
  the HAL, D3D9Ex and composition results separate.
* On hardware check the RAM receipt, guest exit, power release, processor
  parking, and the before/after hashes of the immutable base, GPT, installed
  boot files, overlay map and live overlay blocks. A timed exit alone fails.

## Build and exercise

Use Clang, lld-link, x86_64-w64-mingw32 GCC and windres, Python 3.12,
OpenSSL, osslsigncode, and xorriso. Supply a matching official WDK and SDK
(10.0.26100.0 tested). Run from the repo root. All outputs containing
Windows software, keys, boot files and raw diagnostics must remain private.

```sh
make wddm-x64 WDK="$WDK" SDK="$SDK" CLANG="$CLANG"
python3.12 -B drivers/graphics/wddm/package.py --out "$LAB/package"
python3.12 -B tools/console/build_host.py --source "$MU_EXPORT" \
    --out "$LAB/bench" --wddm-irq
```

For the second profile add `PANEL=1` to make and `--panel` to package.py.
The driver and default INF geometry must match. Each profile needs its own
disposable image and media directory.

1. Use the pinned Mu NT5 export from [prepare.py](../../../firmware/prepare.py).
   The opt-in IRQ patch exposes PCI INTA on GSI 10. BAR2 offsets 0x600,
   0x604, 0x608 and 0x60c hold the signature, write-one-to-clear status,
   enable mask and completion fence. Bits 0 and 1 select fence and vertical
   blank notifications. Other profiles retain their original device.
2. Use an offline disposable copy of the English SP1 x64 test-mode lab image
   with the existing Glass7 logon hook, a COM1 log and a marker file named
   `C:\Glass7\G7LAB\disposable.nt6`. On the clone only, use the generated
   `media/run.cmd` as `C:\Glass7\run.cmd`. Boot with the matching
   `wddm.iso` as D: and no network. The script checks the test certificate
   fingerprint before adding that certificate to the disposable guest.
   The one-use signing key is discarded. Preserve `sha256.json`.
3. For the initial install the QEMU 10.2.0 TCG lab uses standard PCI VGA,
   2 CPUs, 2 GiB RAM, Westmere and IDE. Its local VGA device advertises
   PCI_INTERRUPT_PIN = 1 in pci_std_vga_realize. Stock VGA without that
   resource can fail device start. The driver synchronizes completions in
   software when the Aurora BAR2 signature is absent. This path cannot
   verify the Aurora interrupt controller.
4. Wait for `G7W11 install=0` or 3010 and a clean poweroff. Detach the
   CD and make the clone read-only. Boot that same image with snapshot
   writes or Aurora's `--hdd-cow`, 16 CPUs, 2048 MiB and COM1 capture.
   Save the cold boot log separately. The hook requests a normal restart
   after the probes. Use `--bench` with the Aurora host log.
5. Only after the offline checks pass, use a timed J516c RAM profile with
   `--trial-capture` at pairing and `--trial-timing --trial-console
   --adaptive-cooling --worker-wake --ide-only --agx-present GLASS SHADERS
   --wddm-irq` for the paired build. Keep the existing boot files intact.
   [bench_seed.py](../../../firmware/nvme/bench_seed.py) accepts `--chunks
   DIR --sparse` to store only changed 4 KiB pages. The RAM loader verifies
   the packed hash and combines sparse reads with the immutable base.
   A first write allocates a full 64 KiB RAM line. At least 128 MiB of
   the 256 MiB allocation stays available for guest writes.
6. Save a copy of the most recent 128 KiB firmware receipt before the trial.
   A boot that ends before Windows starts can leave that old receipt in place.
   Supply the old and new records when checking the cold boot capture. Keep
   the source logs with each JSON file. A completed trial with a drawing
   failure emits `passed=false` and exits with status 1. A missing, repeated
   or malformed record exits with status 2.

```sh
python3.12 -B drivers/graphics/wddm/receipt.py "$QEMU_COM" > "$LAB/qemu.json"
python3.12 -B drivers/graphics/wddm/receipt.py "$CSM_COM" --bench "$CSM_LOG" > "$LAB/csm.json"
python3.12 -B drivers/graphics/wddm/receipt.py "$USB_COM" --board "$RAM_RECEIPT" \
    --previous "$PREVIOUS_RECEIPT" > "$LAB/board.json"
```
