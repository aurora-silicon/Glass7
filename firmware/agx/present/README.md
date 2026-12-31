# Windows desktop compute path

## Failure cases for private qualification

* Treat a boot logo, synthetic triangle or zero-filled input as insufficient.
  Exercise the real x64 guest through shell readiness, folder open and close.
  Record GPU work after Windows answers the bench console.
* Check guest pitch, RGB ordering, unused alpha, output stride and centering.
  Reject invalid dimensions and spans before dispatch. Edge groups must
  leave the row padding and letterbox untouched. Compare device memory with
  independently computed integers, including after resolution changes.
* Never race the guest with in-flight GPU work. Snapshot changed rows,
  consume a completed command buffer before reusing either surface, and
  invalidate the shadow on any failure. A skipped frame cannot prove a blit.
* The host Metal experiment uses private buffers. Keep the physical GOP,
  guest GPU capabilities and existing pre-guest AGX safety gates unchanged.
  A Metal result cannot establish G15C launch packets, firmware completion,
  display scanout, accelerated GDI or Aero.

## J516c hardware qualification failures

* Fail closed on a wrong board, unrecognized RTKit, a missing GPU window
  after the stage-1 guard, an unexpected shader bundle or a mismatched Mu
  build. Keep the guard enabled. No guest GPU capability is advertised.
* A persistent disk must never be selected by the RAM-only trial console.
  Check the independently advertised transfer feature at runtime.
* Run on the BSP only. Reject a stale completion, mismatched pixel, timeout
  or unsupported format. Stop submissions, discard both frame histories and
  use the original CPU presenter. Never recycle GPU-visible allocations.
* Cached readback can return old rows or overwrite adjacent data. Keep a
  dedicated page-aligned destination, clean it before GPU ownership, then
  invalidate the affected rows only after verified retirement. Exercise
  non-aligned letterbox edges, repeated dirty bands and changing resolutions.
* A stalled COM1 receive queue can leave the trial waiting until timeout.
  Avoid pre-boot traffic. Never change guest masks, read a byte on the
  guest's behalf or retry a command with side effects. Refuse an unrelated
  console transcript even when commands happen to have the same length.
* Verify the initial private dispatch, a Windows display mode change and
  completed submissions while opening Explorer. Require an unambiguous
  shutdown record, fan release and unchanged disk before counting a pass.
  A private dispatch alone proves nothing about desktop presentation.

## Build the J516c desktop trial

Start with the [standalone RAM console](../../nvme/standalone.md#usb-diagnostics-and-cooling-on-j516c).
Use the pinned Mu export, a public Glass tree containing
`drivers/AppleAgxWddm/core`, and Aurora Mesa at
`0c1abc0aaa158b7634f426c27fe46c9f6c8dc296`. From the Glass7 root, run

~~~sh
umask 077
python3.12 -B firmware/agx/present/compile_present.py \
    --mesa-src "$MESA" --mesa-cache "$LAB/mesa-cache" --out "$LAB/present"
python3.12 -B firmware/prepare.py --source "$MU_NT5_EXPORT" --out "$LAB/desktop" \
    --persistent --smp-jit --cpus 16 --trial-timing --trial-console \
    --adaptive-cooling --ide-only --worker-wake --agx-present "$GLASS" "$LAB/present"
~~~

Here `--persistent` selects the standalone disk interface. The trial
console uses the disposable RAM implementation in Aura. Build Mu with
storage and wireless disabled and copy the complete overlay, including
the library and the INF. Use the same flags from `--trial-timing` onwards
with `firmware/nvme/pair.py` and add `--trial-capture`. Pairing rebuilds
the overlay and byte-compares the library and host code to the Mu inputs.
Apply the Aura patches for Adaptive COM1 in the standalone instructions,
then `firmware/nvme/aura-agx-present.patch`. Copy `hv_g7_agx.inc` with
the other private firmware includes. The new patch validates all seven
iBoot regions against DRAM, reserved memory and the physical framebuffer.
It maps the firmware text read-only plus four writable handoff and page
table regions. Neither firmware data segment is mapped by Aura.
Use the existing bounded trial launcher. Preserve the pre-boot receipt.

The firmware reserves private GPU resources once, after the CPU MMIO
guard is installed and before the worker CPUs start. GPU startup requires
an exact J516c board and supported RTKit image. A 19 × 11 image tests all
209 converted pixels before admitting the presenter. Windows retains its
existing framebuffer driver. No guest commands, physical disk addresses
or scanout pointers enter the shader. The CPU copies completed output to
the panel. The GPU never owns the panel or the Windows framebuffer.

After a full frame, the presenter groups changes into at most four
horizontal bands. A gap of 64 unchanged source rows can start a new band.
Further changes extend the last band once all four are in use. The shader
processes whole rows within each band. The CPU limits the panel copy to
the scaled horizontal bounds of the changes. A mode switch forces a fresh
full frame. In the serial log, `span` includes gaps between bands, `px`
counts pixels copied to the panel and `verified` counts frames with the
extended sample checks. These counters accumulate across mode changes.

Use a 240-second RAM trial and the disposable console image. On the host,
start the capture as soon as the dedicated secondary CDC device appears.
Leave the desktop untouched. The tool waits 76 seconds before its first
ping to keep host traffic out of startup. It runs the
[Explorer sequence](../../../docs/hardware.md#j516c-crash-and-explorer-investigation)
with a two-second delay after shell readiness and between opens, omitting
the optional `load` command. It checks both event channels and asks Windows
to restart. All six windows must open, respond and close.

~~~sh
python3.12 -B firmware/agx/present/capture_desktop.py --device "$CDC" > "$LAB/console.jsonl"
~~~

Wait for the return to Arch, check the base, maps, live blocks, GPT and
boot hashes, and read the fresh 128 KiB trial record. Verify the boot with

~~~sh
python3.12 -B firmware/agx/present/verify_desktop.py "$LAB/receipt" \
    --previous "$LAB/preboot" --console "$LAB/console.jsonl" > "$LAB/result.json"
~~~

At each complete host request the BSP records the line length, CRC32 and
number of completed copies. The verifier reconstructs each request from
the command and random ID echoed by Windows. It requires new copies
between every `folder` and its following `status`. Keep both raw logs
private. A copy count is
neither a panel refresh rate nor a measure of GPU speedup. This path
does not implement Direct3D, Aero, a WDDM driver or accelerated GDI.

### Preinstalled XDDM guest failure cases

A Windows PnP install spans several reboots. A one-boot RAM test must start
with the installed files, registry, and driver store from the same powered-off
disposable image. Replaying only a startup script can silently test VgaSave.
The normal 256 KiB boot-script seed cannot hold a driver store. For a large
seed, reject a wrong base or seal, changed boot line, missing, truncated,
swapped or corrupt file, source outside the paired ESP, unordered line
addresses, and a guest that leaves too little RAM for writes. Keep the
installed COW maps entirely outside the trial fence. Require a fresh receipt,
a successful Windows driver report, matching AGX mode reports and clean
shutdown. Confirm both banks and all live overlay blocks are unchanged.

### Repeating the combined XDDM and G15C test

Use the [Windows 7 qualification](../../../drivers/graphics/vbe/qualification.md)
image **after** the trust and PnP reboots and **before** the automatic
mode test. Only use a disposable guest. Compared with a script-only seed,
the Driver Store and registry changes need more space. Build an external
RAM seed from the original sealed image and the powered-off lab image.

~~~sh
python3.12 -B firmware/nvme/bench_seed.py --base "$BASE" --bench "$LAB/install.raw" \
    --seal "$BINDING/seal.bin" --out "$LAB/g7_bench.h" --chunks "$LAB/chunks"
~~~

Follow the desktop trial build above. Copy this header to the Aura Windows
directory in place of the console exercise seed. Apply the extra
`firmware/nvme/aura-ram-seed.patch` after the AGX patch. It requires the
G15C RAM trial profile. The file names are fixed and the loader uses the
same ESP and directory as the paired `Glass7/mu.fd`. Check free space and
copy only the generated G7Snn.BIN files alongside it, refusing collisions.
Remove the verified files after the trial. They contain private guest data.

The loader stages up to 128 MiB in 8 MiB pieces before closing the ESP.
Each index selects a whole 64 KiB guest line. The monitor verifies the
seal, strictly increasing indices and the SHA-256 of the concatenated data
before allowing guest I/O. At least half the 256 MiB trial RAM remains
for writes. The NVMe fence still excludes the installed overlay. The
ordinary inline seed and installed builds require no additional files.

Use a 370-second limit. Capture the dedicated CDC stream at 115200 in raw
mode without sending commands. The guest automatically changes mode,
runs GDI checks and restarts. After the return to Arch compare the saved
overlay maps and every live block with the preboot copy. Extract the
fresh receipt as in the desktop trial. Keep the receipt, serial file and
paired firmware hashes together for this boot.

~~~sh
python3.12 -B firmware/agx/present/verify_xddm.py "$LAB/receipt" \
    --previous "$LAB/preboot" --console "$LAB/guest.bin" > "$LAB/xddm.json"
~~~

The verifier matches the order of Windows mode changes and restorations
against complete GPU mode transitions and their output rectangles.
The two logs do not carry a shared nonce. Preserve capture provenance.
The AGX checks sample private output before CPU scanout. They cannot
confirm physical panel pixels or attribute a timing improvement to the GPU.
