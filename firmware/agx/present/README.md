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
