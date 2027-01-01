# Windows 7 Aero on the development Mac

## Failure cases to rule out

* Refuse the original NVMe disk, links to block devices, shared images,
  an unpinned runtime, mixed driver files and snapshots mistaken for installs.
* Check the WDDM driver after a cold boot. Windows can stage an INF and
  keep Standard VGA. A running service alone does not prove composition.
* Check the adapter, D3D9Ex, an actual draw, readback and presentation.
  Keep CPU rendering separate from GPU results. Never count a background
  image, transparent theme setting, process or registry key as an Aero pass.
* Check DWM again after drawing. A driver reset or failed presentation can
  silently turn composition off. Check the host log for the actual GPU.
* Keep this device separate from the standalone Bochs VBE adapter. Driver
  installation here must have no effect on Arch, the physical NVMe guest,
  its test certificates or its rollback image.

## What runs where

| Windows 7 Professional SP1 x64 (7601) | Standalone Aurora firmware | Separate macOS VM |
| --- | --- | --- |
| Display | Glass7 XDDM on PCI 1234:1111 | VMware SVGA 3D WDDM on 15ad:0405 |
| Direct3D 9 and 9Ex | App-local x64 SwiftShader on the CPU | Windows D3D9 through SVGA3D, DXVK and MoltenVK |
| Direct3D 11 | Explicit WARP, feature level 10_1 | Explicit WARP, feature level 10_1 |
| Aero Glass | No composition | Composited windows and transparent frames |

The G15C presenter on the J516c scales and converts a framebuffer. The
installed XDDM package has no WDDM user-mode driver. The separate
[disposable WDDM trial](../../drivers/graphics/wddm/) adds an x64
CPU renderer for the Windows D3D9 runtime on the same virtual PCI device.
Do not install VMware drivers on that adapter. Replacing an application's
D3D9 library cannot enable DWM. An application that insists on a hardware
D3D11 device still cannot run here.

Build from the repository root with MinGW-w64 and Python 3.12.

~~~sh
make aero-x64
~~~

Keep every image, extracted binary, COM1 capture and screenshot in an
owner-only directory outside this checkout. Use only a licensed Windows
lab copy that boots on IDE with no network and has the disposable marker
`C:\Glass7\G7LAB\disposable.nt6`. Finish or disable any prior lab startup
tasks on that copy first. The display checks run in the interactive session.

## Hosted WDDM and Aero

The external [Aero on Apple Silicon v1.1.0](https://github.com/The-Sequence/aero-on-apple-silicon/releases/tag/v1.1.0)
runtime supplies its patched QEMU, SVGA3D and DXVK implementation.
Use its `aero-runtime-macos-arm64.tar.gz` and the original
[VMware Tools 10.3.10 Windows ISO](https://packages.vmware.com/tools/releases/10.3.10/windows/VMware-tools-windows-10.3.10-12406962.iso).
Check the applicable licenses. The repository contains neither download.
The host needs Apple Silicon macOS with Homebrew MoltenVK, the Vulkan
loader, the runtime's dynamic libraries, 7-Zip and xorriso. `host.py`
verifies both download hashes before extraction and copies only the x64
display package to the guest CD. No clipboard, shared folders, USB
passthrough, virtual NIC or physical disks are configured.

Use a powered-off, read-only 24 GiB raw **file**. Choose a new directory
for `WORK`. The original disk stays read-only. The new disk is writable.

~~~sh
python3.12 -B tools/aero/host.py prepare --work "$WORK" --image "$RAW" \
  --runtime "$RUNTIME_TGZ" --tools "$TOOLS_ISO"
python3.12 -B tools/aero/host.py boot --work "$WORK" --media
~~~

1. From an elevated guest prompt on this copy, run `D:\INSTALL.CMD`
   (adjust the CD letter if needed). Restart Windows. Windows should show
   VMware SVGA 3D and driver 8.16.1.24. Do not disable driver verification.
2. Run `D:\GLASS.CMD` elevated. Allow the WinSAT desktop assessment and
   theme switch to finish. Shut down from Start, then cold boot again
   with `--media`. Use `--snapshot` only to discard that session's changes.
3. Run `D:\VERIFY.CMD`, with no other program using COM1. Leave the test
   windows visible. Shut down normally. The host prints the boot directory
   at startup. Keep its three log and session files together.
4. Produce a checked JSON receipt. Launch future sessions without the CD.

~~~sh
python3.12 -B tools/aero/receipt.py --hosted "$BOOT_DIR" >"$LAB/hosted.json"
python3.12 -B tools/aero/host.py boot --work "$WORK"
~~~

The receipt requires an Apple GPU in the DXVK log, the Windows system
D3D9 library, a WDDM adapter, nine pixel checks across three D3D9 tests,
a visible WARP draw, and a transparent composited frame. G7GLASS places
one window behind another, changes it from red to blue and back, flushes
the compositor and samples the center of its own front window. The
front window has to remain on top through both transitions.

## Standalone software rendering

Use the x64 ZIP from [SwiftShader-EX v4.0.0-20180222](https://github.com/ddrmax/swiftshader-ex/releases/tag/v4.0.0-20180222).
This is a third-party experimental build. The checksums pin the tested
bytes and do not establish publisher authenticity. Keep the test offline.

~~~sh
python3.12 -B tools/aero/standalone.py --swiftshader "$SWIFT_X64_ZIP" --out "$LAB/kit"
~~~

The kit writes only a new host directory and a SHA-256 manifest. For an
interactive test copy the `D3D` folder to the disposable guest. Run
`G7D3D.EXE` first, then `SW\G7D3D.EXE`. Only the latter has the software
DLL beside it. A compatible x64 application can use the same DLL in its
own private directory if it loads D3D9 by name. Remove that local DLL
to undo the change. Never replace Windows DLLs or copy this build into
a 32-bit program. No software DLL is needed for `G7D11.EXE --warp`.

For automated testing use a disposable, powered-off XDDM lab copy with
the startup hook and `G7LAB\VBEGFX.EXE`. The trial waits for Explorer
and a successful display-mode dry run so it cannot qualify a hidden
logon desktop. Stage `D3D` at `C:\Glass7\D3D` and `trial.cmd` as
`C:\Glass7\RUN.CMD` on that copy only. **The script restarts Windows.**
It writes only the required fields to COM1 to avoid overrunning the
firmware serial buffer. On a copy with an empty startup slot, use the
[offline NTFS tool](../stage/). It refuses to overwrite a prior RUN.CMD.

~~~sh
python3.12 -B tools/stage/stage.py --backend "$G7NTFS" --source "$XDDM_RAW" \
  --output "$LAB/trial.raw" --run-cmd "$LAB/kit/trial.cmd" \
  --drivers-dir "$LAB/kit/D3D" --drivers-subdir D3D --receipt "$LAB/stage.json"
~~~

Test the same image under the emulator with
copy-on-write first. For hardware follow the
[bounded XDDM RAM trial](../../firmware/agx/present/#repeating-the-combined-xddm-and-g15c-test)
with the private RAM seed and an independent capture of Windows COM1.
Confirm the original image, both maps, live blocks and boot files again
before relaunching the installed desktop.

~~~sh
python3.12 -B tools/aero/receipt.py --standalone "$COM1" >"$LAB/standalone.json"
~~~

The two initial exit codes of 1 are required negative controls on this
XDDM profile. The receipt also requires successful Windows completion,
an app-local renderer reporting software, the same nine D3D9 pixel checks
and an exact D3D11 frame hash. G7D11 draws with embedded shader model 4
bytecode and checks readback and three visible colors. An occluded DXGI
present can fall back to a verified GDI copy. The receipt names both the
renderer and the final presentation path.

To verify a J516c run, include the 128 KiB trial record and the same
region saved before the trial. The verifier rejects an unchanged record,
a persistent disk session, a G15C fallback or a missing guest restart.

~~~sh
python3.12 -B tools/aero/receipt.py --standalone "$COM1" \
  --firmware "$LAB/receipt.bin" --previous "$LAB/preboot.bin" >"$LAB/j516c.json"
~~~
