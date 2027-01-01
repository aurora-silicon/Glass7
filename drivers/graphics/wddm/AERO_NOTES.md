# Windows 7 desktop composition checks

The target is active DWM composition that survives Present and a visible
change through the glass region of a test window. Run the PS20 disposable
image, retain its serial output, and use `receipt.py --require-shader
--require-linear --require-aero`. The Aero theme, a running dwm.exe and
a successful call to DwmEnableComposition are insufficient on their own.

## Observed behavior

In the disposable Windows 7 SP1 guest, KMT reported driver model 1105,
the primary adapter reported g7umd.dll, the theme was active, and both
D3D9 and 9Ex passed. DwmEnableComposition returned S_OK. Composition
stayed off before and after Present. The glass test saw zero change in
both color channels.

In a separate diagnostic snapshot on QEMU, restarting UxSms started a
new dwm.exe. The Application log recorded another Desktop Window Manager
event 9007 during that boot. KMT continued to report 1105. To distinguish
stale installation events, record the guest clock, current event and
service state, then repeat after the restart. QEMU lacks the virtual
interrupt used by Aurora's WDDM path. Keep those results separate.

## What the driver can offer

* The primary surface has a page-aligned GPU address. A page can start
  partway through a row. Program the DISPI X and Y offsets from the
  byte offset and retain the surface bounds check. Clear X before
  programming Y to avoid an out-of-range intermediate address.
* VidMm has a 128 MiB aperture for locked system pages. The adapter
  allocates a 256 KiB mapping table on x64 and must handle allocation
  failure. BAR0 still contains 16 MiB. A larger aperture alone did not
  change the QEMU feature-level 9_1 result of `0x8007000E`.
* The PS20 lab profile processes vertices in the UMD. It supports
  eight 2D texture inputs, 2x anisotropic minification, linear StretchRect,
  and private CPU depth and stencil surfaces. The [Windows draw checks](MULTITEXTURE.md)
  and [native shader trials](TRANSLATION.md) cover different paths.

## Tracing the Windows 7 SP1 device request

Run the probe with the compositor device flags (0x99) and record every
level separately. On QEMU without the Glass IRQ registers, the previous
driver failed the VSync request with STATUS_NOT_SUPPORTED. Device creation
then stopped with 0x8007000E. Reporting the missing callback through
STATUS_NOT_IMPLEMENTED lets the request continue. No IRQ is fabricated.
The Glass IRQ path still uses the hardware registers.

Aurora's instrumented guest reopened the adapter via d3d10level9.dll,
queried the driver's capabilities, and closed it before UMD device
creation. The returned HRESULT was 0x80004002. The updated QEMU run now
reaches the same HRESULT. Track this independently from event 9007.
The Windows 7 SP1 level 9_1 capability table checks at least eight blend
stages, eight simultaneous textures, 2x anisotropy and a maximum volume
extent of 256. The receipt reports the missing numeric minima separately.
The PS20 build meets three of those four numeric minima. Comparing the
compiled D3DCAPS9 fields against the x64 SP1 minimum table shows these
remaining mismatches.

| Field | Missing value | Feature |
| --- | --- | --- |
| Caps2 | 0x00020000 | Fullscreen gamma |
| ShadeCaps | 0x00000200 | Gouraud-interpolated specular color |
| TextureCaps | 0x00004800 | Cube maps and mipmapped textures |
| MaxVolumeExtent | 256 required, 0 exposed | Volume textures |

Windows also checks additional texture formats and per-format operations.
Keep unsupported flags clear. A passing D3D9 draw or an empty list of
numeric shortfalls cannot qualify the compositor.

A second diagnostic used Aurora CSM with the WDDM interrupt extension,
the expanded aperture and the PS20 package. The driver and API checks
ran before a UxSms restart. The guest recorded event 9007 at 21:46:08,
the restart began at 21:46:52, event 9009 followed at 21:46:55, and a
new 9007 followed at 21:46:59. Both live probes returned composition
off and zero color deltas. The same run passed ten Metal triangle
checks and seven software texture samples. This reproduces the event
without relying on QEMU's interrupt limitations. The service restart
was confined to disposable snapshots.

## Reproducing hardware device creation on Windows 7 SP1

The original feature-level 9_1 request used BGRA support. The installed
SP1 build of dwmcore uses a different set of flags. Using matching
public symbols, we identified two separate checks that can report event
9007. The GDI check tests bit 23 of the display flags when enumerating
with argument 2. The media integration layer checks the capabilities
returned by the composition engine. That engine looks up the adapter
by LUID and queries device capabilities using a Direct3D 10.1 device.
An event number alone cannot distinguish the two failures.

Run `D3DCHECK.EXE --request-composition` on disposable PS20 media and
capture the entire serial log. The new `dwm_display` line compares the
primary display name from both enumerations. The new `dwm_device` line
reports the results of calling D3D10CreateDevice1 on the adapter whose
LUID matches KMT. The probe uses hardware devices and the observed SP1
flags (0x99). It tries every candidate from 10_1 down to 9_1 until one
succeeds. This probes the API independently of DWM's driver policy.
The compositor itself can skip levels based on that policy.

QEMU, Aurora CSM and the J516c [combined RAM trial](../../../firmware/agx/TRIANGLE.md#combined-ram-profile)
reported alternate flags 0x00900005 on the matching primary adapter.
Bit 23 was present. These are the hardware device creation results
from the disposable Windows 7 SP1 x64 guest.

| Feature level | QEMU | Aurora CSM | J516c |
| --- | --- | --- | --- |
| 10_1 and 10_0 | 0x887A0004 | 0x887A0004 | 0x887A0004 |
| 9_3, 9_2 and 9_1 | 0x8007000E | 0x80004002 | 0x80004002 |

On J516c the original BGRA request also returned 0x80004002 at 9_1.
Changing the flags alone was insufficient. The same boot retired 135
G15C submissions for 2,058 opaque triangles and verified converted
desktop frames. D3D9 and 9Ex both returned 0x8876086C when asked for
hardware vertex processing. Both could draw with software vertex
processing. The Aero theme was active but composition stayed off after
Present and both glass deltas were zero. The probe cannot identify
the first failing call inside DWM.

Track `direct3d.dwm_device` in the JSON receipt as hardware vertex processing
and additional texture formats become available.
Keep the display and API checks separate from `--require-aero`. Only
actual composition and a changing background qualify the glass path.

## Feature Level 9_1 and live Aero Glass (2027-01-01)

All remaining Windows 7 SP1 Feature Level 9_1 and DWM composition
requirements are now implemented in the experimental `PS20=1` profile
(leaving the regular `PS20=0` build isolated and unchanged).

### Summary of driver changes

* **KMD (`g7w11.sys`, gated by `G7_LAB_TRIANGLE`)**:
  * Fullscreen gamma ramp (`D3DKMDT_GAMMA_RAMP_RGB256x3x16`) in
    `G7UpdateActiveVidPnPresentPath`.
  * 60 Hz QPC-derived `G7GetScanLine`.
  * Multi-allocation `G7CreateAllocation` keeping `SHAREDPRIMARYSURFACE`
    in Segment 1 with `EvictionSegmentSet = 0`, plus `FlipImmediateMmIo`
    and VSync-backed `FlipOnVSyncMmIo` / `FlipOnVSyncWithNoWait` when
    the Glass IRQ extension is present.
  * `DxgkDdiRender` (`G7Render`) with SEH + `ProbeForRead` validation and
    `BLIT.force_opaque` (`X8R8G8B8 -> A8R8G8B8`) so cross-process
    redirected D3D9/9Ex `Present()` blits into DWM-owned shared surfaces
    succeed without failing `dxgkrnl` CPU-lock checks.
* **UMD (`g7umd.dll`, gated by `G7_LAB_PS20`)**:
  * Complete FL 9_1 capability set and 16-entry `FORMATOP` table
    (`L8`, `A8`, `V8U8`, `Q8W8V8U8`, `V16U16`, `DXT1`..`DXT5`, sRGB
    read/write, cubemaps up to 72 subresources, 3D volume textures up to
    256 extent, mipmaps, specular Gouraud `oD1`/`v1`/FF, `UpdateWInfo`,
    and `OpenResource` `AlphaOverride`).
  * Full Shader Model 1.1–1.4 (`vs_1_1`, `ps_1_1`..`ps_1_4`) support
    required by `WinSAT.exe` (`SimplePixelShader`/`RTPixelShader`).
  * Redirected DWM `Blt` submission via `pfnRenderCb` -> `G7Render` with
    `Begin/Continue/EndPresentToDwm` batching.
  * Fast Aero/WinSAT software rasterization: compile-time PS classifier
    (`ps_fast_kind`), 1:1 SSE2 and fixed-point span blitters, hoisted
    bilinear `StretchRect`, SSE2 4-pixel PS batches, and 16-CPU
    work-stealing `ntdll` thread-pool scanline dispatch (`TpAllocWork`).
  * Direct3D 9 viewport transform alignment (`umd_viewport_transform`
    maps NDC `[-1, +1]` to `[vp.x, vp.x + vp.w]` without subtracting an
    extra `-0.5`, matching `d3d10level9.dll`'s `-1/W, +1/H` vertex shader
    offset for pixel-exact 1:1 DWM composition).

### Verification results (`package.py --ps20 --queue-stress --aero`)

All three environments booted the exact same signed `aero10` Windows 7
SP1 x64 image and ran genuine `winsat dwm` (zero registry overrides)
followed by `uxsms` restart and the full `G7GFX`, `D3DCHECK`, `G7D3D`,
and `G7GLASS` suites:

| Metric | QEMU TCG (`-smp 2`) | Aurora Metal CSM (`16` vCPUs) | Physical J516c M3 Max (RAM-only) |
| --- | --- | --- | --- |
| Genuine `winsat dwm` | `1546.16 MB/s` (`rc=0`) | `94.70 MB/s` (`rc=0`) | `119.31 MB/s` (`rc=0`) |
| `D3D10CreateDevice1` (`0x99` FL 9_1) | `0x00000000` (`0x9100`) | `0x00000000` (`0x9100`) | `0x00000000` (`0x9100`) |
| `D3DCHECK fl91_caps` & `fl91_fmts` | Pass (all 6 caps + 9 fmts/sRGB) | Pass (all 6 caps + 9 fmts/sRGB) | Pass (all 6 caps + 9 fmts/sRGB) |
| `D3DCHECK glass` (`opq=0`, `occ=0`) | `dr=194 db=173 ok=1` | `dr=194 db=173 ok=1` | `dr=194 db=173 ok=1` |
| `G7GLASS` (`composition=1 opaque=0`) | `red=132 blue=110 verified=1` | `red=242 blue=153 verified=1` | `red=132 blue=110 verified=1` |
| `G7D3D` (`dwm_composed=1 aero_glass_ok=1`) | Pass (HWVP + SM2 + depth + aniso) | Pass (HWVP + SM2 + depth + aniso) | Pass (HWVP + SM2 + depth + aniso) |
| Native GPU draws (`2,062` primitives) | CPU fallback | `137/137` (`host-metal`, `peak=4`) | `137/137` (`g15c-ta-fs`, `native_agx=true`, `peak=4`) |
| Scanout / desktop presentation | `G7GFX` 5/5 | `scanout_pattern=true` | `720` GPU desktop frames (`11` verified) |
| `receipt.py --require-aero --require-fl91` | **PASS** | **PASS** | **PASS** (`--require-combined --require-sm2`) |

On J516c, pre- and post-trial verification confirmed the partition map,
boot hashes, and all 49,938 live blocks of the installed Windows disk
remained byte-identical. The temporary `G7W168` files were removed and
the installed 1728×1117 desktop was restored and verified over USB.
