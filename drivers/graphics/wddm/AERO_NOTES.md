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
* The shader trial implements bilinear sampling for one 2D texture.
  Windows processes vertices in software. The adapter still reports
  one texture stage, no volume textures and no depth or stencil
  capabilities. It lacks general hardware vertex processing and flips.
  The bounded triangle trial cannot supply those capabilities to DWM.

Track the D3D10.1 BGRA feature-level 9_1 probe independently of event
9007. The Aurora CSM and J516c previously returned `0x80004002` for
that request. These observations identify missing functionality but
do not establish which check stopped the compositor. Keep unsupported
capabilities disabled and retain the live glass check.

A second diagnostic used Aurora CSM with the WDDM interrupt extension,
the expanded aperture and the PS20 package. The driver and API checks
ran before a UxSms restart. The guest recorded event 9007 at 21:46:08,
the restart began at 21:46:52, event 9009 followed at 21:46:55, and a
new 9007 followed at 21:46:59. Both live probes returned composition
off and zero color deltas. The same run passed ten Metal triangle
checks and seven software texture samples. This reproduces the event
without relying on QEMU's interrupt limitations. The service restart
was confined to disposable snapshots.
