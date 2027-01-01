# Glass7 WDDM 1.1 UMD <-> Miniport Interface

This document defines the contract between the user-mode D3D9/D3D9Ex driver
(`g7umd.dll`) and the existing WDDM 1.1 kernel miniport (`g7w11.sys`).

The first UMD increment is designed to integrate with the **existing miniport
without requiring immediate kernel changes**.

## 1. Active UMD <-> KMD Contract (Works As-Is)

### 1.1 DDI Interface Versions
* Miniport (`miniport.c`): `DXGKDDI_INTERFACE_VERSION_WIN7` (`0x2005`),
  `WDDMVersion = DXGKDDI_WDDMv1`, `SchedulingCaps.MultiEngineAware = 1`,
  `NbAsymetricProcessingNodes = 1`.
* UMD (`umd.c`): `D3D_UMD_INTERFACE_VERSION_WIN7` (`0x2003`), exported
  `OpenAdapter` accepting `Interface == 9`.

### 1.2 Kernel Context Creation (`G7CreateContext`)
* In `CreateDevice`, the UMD calls `pfnCreateContextCb` with:
  * `NodeOrdinal = 0`
  * `EngineAffinity = 1`
  * `Flags.Value = 0`
* The UMD uses the returned `hContext` solely for `pfnPresentCb` and destroys it
  in `DestroyDevice` via `pfnDestroyContextCb`.
* Because `G7Render` (`dispatch.inc`) returns `STATUS_NOT_SUPPORTED`, the UMD
  **never calls `pfnRenderCb`**.

### 1.3 Allocation Private Driver Data (`SURFACE` in `memory.inc`)
Every kernel allocation submitted via `pfnAllocateCb` MUST pass
`NumAllocations == 1` and a 32-byte `G7_KMD_SURFACE` struct identical in layout
to `SURFACE` in `memory.inc`:

```c
typedef struct {
    UINT            type;    /* offset 0:  1=SHAREDPRIMARY, 2=SHADOW, 3=STAGING, 4=GDI */
    UINT            width;   /* offset 4:  1..4096 */
    UINT            height;  /* offset 8:  1..4096 */
    UINT            pitch;   /* offset 12: must equal width * 4 */
    UINT            usage;   /* offset 16: 0 for D3D9 allocations */
    D3DDDIFORMAT    format;  /* offset 20: D3DDDIFMT_X8R8G8B8 (22) or D3DDDIFMT_A8R8G8B8 (21) */
    D3DDDI_RATIONAL refresh; /* offset 24: {Numerator, Denominator} (8 bytes) */
} G7_KMD_SURFACE;            /* total: 32 bytes */
```

Constraints enforced by `G7CreateAllocation` (`memory.inc`):
* `type`:
  * `1` (`D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE`) -> Segment 1 (16 MiB
    CPU-visible write-combined VRAM BAR). Used by UMD for `Flags.Primary == 1`
    allocations (with `D3DDDI_ALLOCATIONINFO.Flags.Primary = 1` and
    `VidPnSourceId` copied from `D3DDDIARG_CREATERESOURCE`).
  * `2` (`D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE`) -> Segment 2 (128 MiB
    cache-coherent aperture, `Flags.CpuVisible = 1`, `Flags.Cached = 1`,
    `Flags.SynchronousPaging = 1`). Used by UMD for all non-primary video-memory
    2D surfaces (render targets, swapchain backbuffers, textures, offscreen
    surfaces) so CPU software rendering and readback operate on cached memory
    without exhausting the 16 MiB VRAM BAR.
* `pitch == width * 4` and `(UINT64)height * pitch <= 16 MiB`.
* `OpenResource` reads the same 32-byte `G7_KMD_SURFACE` blob from
  `pOpenAllocationInfo[0].pPrivateDriverData` (which works for both Win32k/GDI
  shared primaries created via `G7GetStandardAllocationDriverData` and
  D3D9/D3D9Ex shared surfaces created by `g7umd.dll`).

### 1.4 CPU Mapping (`pfnLockCb` / `pfnUnlockCb`)
* `G7AcquireSwizzlingRange` returns `STATUS_NOT_SUPPORTED`; the UMD **never**
  sets `D3DDDICB_LOCKFLAGS.AcquireAperture`.
* For VidMm-backed surfaces, the UMD uses `pfnLockCb` with `Flags.LockEntire = 1`
  (honoring synchronization with prior `Present` submissions) and unlocks via
  `pfnUnlockCb` before `Present`, `SetDisplayMode`, or `DestroyResource`.
* `D3DDDIPOOL_SYSTEMMEM` surfaces and vertex/index buffers stay purely in user
  memory (preallocated `pSysMem` from `d3d9.dll` or private UMD heap) and do not
  create kernel allocations.

### 1.5 Presentation (`pfnPresentCb` -> `G7Present`)
* The UMD calls `pfnPresentCb` with `hContext`, `hSrcAllocation`, and
  `hDstAllocation` (`0` when `hDstResource == NULL`, allowing `dxgkrnl` to
  resolve the active GDI primary).
* `G7Present` (`present.inc`) currently accepts only:
  * `Flags.Value == 1` (`Blt`) with 1:1 `SrcRect`/`DstRect` dimensions
  * `Flags.Value == 2` (`ColorFill`)
* Unsupported modes (e.g. `Flip`, stretched present, color-keyed present)
  propagate the real `HRESULT` error returned by `pfnPresentCb` / `G7Present`.

### 1.6 Private Adapter Info (`G7QueryAdapterInfo`)
* `G7QueryAdapterInfo` currently handles `DXGKQAITYPE_DRIVERCAPS` and
  `DXGKQAITYPE_QUERYSEGMENT`, returning `STATUS_NOT_SUPPORTED` for
  `DXGKQAITYPE_UMDRIVERPRIVATE`.
* The UMD does **not** require `pfnQueryAdapterInfoCb` to succeed.

## 2. Optional Future Miniport Extensions (Not Required for Increment 1)

If later increments expand beyond 32-bit windowed software D3D9/D3D9Ex:
1. **Fullscreen Flip & Stretched Present (`present.inc`)**: Extend `G7Present`
   to handle `Flags.Flip` (via `SetVidPnSourceAddress`) and unequal
   `SrcRect`/`DstRect` dimensions.
2. **Additional Allocation Types (`memory.inc`)**: Add a versioned UMD private
   allocation tag alongside `SURFACE` to support `NumAllocations > 1` (shared
   mipmapped textures), depth/stencil formats (`D24S8`/`D16`), and arbitrary
   linear buffers if GPU-side DMA rendering is added later.
3. **Private Adapter Info (`miniport.c`)**: Optionally answer
   `DXGKQAITYPE_UMDRIVERPRIVATE` with a versioned header reporting live display
   geometry, VRAM size, and IRQ capability.
4. **Driver Packaging (`g7w11.inf`)**: `g7w11.inf` already lists
   `UserModeDriverName = g7umd.dll` and `InstalledDisplayDrivers = g7umd`, and
   `package.py` already signs and packages `g7umd.dll`; no INF changes are
   required to test this UMD increment.

## 3. Where native G15C rendering would connect

The current `G7SubmitCommand` in [present.inc](present.inc) can finish a
submission immediately after its synchronous CPU blit. That ordering
would corrupt a surface reused while the GPU was still drawing. The
firmware's [desktop conversion](../../../firmware/agx/present/G7PresentFrame.inc)
reads an already rendered framebuffer. Its frame counter cannot prove
that a particular Direct3D draw completed.

Three Aurora implementations show how to separate these operations.

* Linux `cc145705c592`, `drivers/gpu/drm/asahi/m3/m3_submit.rs`. A queued
  packet retains the VM mapping guard. On failure it quarantines the
  mappings before publishing an error fence. Completion ownership alone
  cannot establish that firmware stopped accessing the buffers.
* Mesa `0c1abc0aaa1`, `src/aurora/lib/agx_device_d3dkmt.c`. The Windows
  submission path prepares staging, references and dependencies before
  the first wait, then submits and signals on the same context. Its GPU
  virtual addresses and monitored fences assume a newer Windows ABI.
* Glass `78315cf4`, `drivers/AppleAgxWddm/core/agxw_submit.c`. The
  preflight step validates command and private data before reserving,
  materializing and arming a transaction. The host owns firmware IDs.

The [RAM-only triangle path](../../../firmware/agx/TRIANGLE.md) uses
`pfnEscapeCb` and a bounded mailbox. Firmware validates the inputs and
renders into a private surface. Windows retains its render-target lock
until the UMD expands the completed coverage mask. The GPU never needs
a pointer into guest memory.

For asynchronous rendering, use a versioned, bounded operation such as
a solid fill through `pfnRenderCb` and `G7Render`. Resolve the target from
a validated allocation and patch list. Keep the allocation resident
through device completion, then signal the corresponding Windows fence.
A useful hardware result pairs one guest submission ID with a G15C
completion and a matching Windows readback before Present. Fault and
preemption runs must show that no early fence lets another job reuse a
live target. Keep CPU fallback and scanout counters separate.
