# 1728×1117 Panel Mode & Prolonged Interactive Aero Soak Failure Modes

Pre-implementation audit and failure-mode specification for Glass7's experimental
Windows 7 SP1 x64 WDDM 1.1 + Aero Glass + G15C/Metal `accel2d` stack at native
J516c half-Retina panel resolution (`1728×1117`, 32 bpp, `pitch = 6912 B`,
`surface = 7,720,704 B`), plus the standalone `g7soak.exe` interactive Aero soak
probe. Documented before writing code or patches per `AGENTS.md`.

---

## 1. Exact Geometry & Resource Budgets (`1728×1117` vs `800×600`)

| Parameter | Baseline (`800×600`) | J516c Panel (`1728×1117`) | Ratio / Notes |
| --- | --- | --- | --- |
| Active resolution (`WIDTH × HEIGHT`) | `800 × 600` | `1728 × 1117` | `1117` is **prime** (`% 16 = 13`, `% 8 = 5`, `% 4 = 1`) |
| Virtual timing (`TOTAL_W × TOTAL_H`) | `1056 × 628` | `1888 × 1150` | `PIXEL_RATE = 130,272,000 Hz` (`60.000 Hz` exact) |
| Row pitch (`WIDTH × 4`) | `3,200 B` | `6,912 B` | `6912 = 432 × 16` (16 B aligned; crosses 4 KiB pages every row) |
| Surface byte size (`pitch × height`) | `1,920,000 B` (`1.831 MiB`) | `7,720,704 B` (`0x75CE00`, `7.363 MiB`) | `4.02×` baseline |
| 4 KiB page-aligned VidMm size | `1,921,024 B` (`469` pages) | `7,720,960 B` (`0x75D000`, `1,885` pages) | 2 primaries = `15,441,408 B` (`0xEB9E00`) <= `16 MiB` BAR0 |
| BAR0 Segment 1 (`16 MiB`) capacity | `8` full surfaces | **`2` full surfaces** (`1.27 MiB` spare) | 3rd primary or 1728×1117 staging surface overflows BAR0 |
| Second primary DISPI offset (`0x75D000`) | `y=600, x=256` | **`y=1117, x=64`** (`1,930,240 = 1117×1728 + 64`) | Non-zero `X_OFFSET` required on page-aligned 2nd primary |
| 16 KiB UAT GPU pool pages per surface | `118` pages (`1.844 MiB`) | **`472` pages** (`7.375 MiB`) | `ceil(7,720,704 / 16,384) = 472` |
| 64 MiB `accel2d` GPU pool (`4096` pages) | `34` full surfaces | **`8` full surfaces** (`3,776` pages, `320` spare) | High LRU & external fragmentation pressure |
| 16 MiB `accel2d` `src == dst` scratch | `8.7×` headroom | `2.17×` headroom (`7.36 MiB <= 16 MiB`) | Single full-screen self-blit/blur fits cleanly |
| 64 KiB `accel2d` descriptor page PFNs | `1,876 B` / surface | `7,540 B` / surface (`1,885 × 4 B`) | Max `8` Aperture full-screen descs/sub-batch (`60,320 B`) |
| 128 MiB VidMm Segment 2 aperture | `69` full surfaces | **`17` full surfaces** (`32,768` 4 KiB pages) | Comfortably holds DWM + ~8 windows; evicts cleanly >128 MiB |
| J516c GOP 2× upscale target | `2978 × 2234` (letterboxed) | **`3456 × 2234`** (full panel, `0,0`) | `2234` is not `/8` or `/16` (`% 8 = 2`, `% 16 = 10`) |

---

## 2. Real Bugs Discovered in the 1728×1117 & Prolonged Aero Soak Audit

All five bugs below were identified directly in source inspection and are fixed
in [panel_audit.patch](panel_audit.patch):

### FM-P1B-01 (CRITICAL) — 64 MiB `accel2d` GPU Pool External Fragmentation -> Spurious `G7_2D_ERR_POOL_FULL` & Silent Frame Drops

* **Locations**:
  * `firmware/agx/present/g7_2d_submit.c` (`pool_find_run`, `evict_one_lru`, `ensure_resident`)
  * `tools/console/accel2d.inc` (`g72m_pool_find_run`, `g72m_evict_one_lru`, `g72m_ensure_resident`)
  * `drivers/graphics/wddm/present.inc` (`G7SubmitCommand` casts `(void)g7_2d_exec_ops(...)`)
* **Mechanism**:
  At `1728×1117`, each full-screen surface needs **`472` contiguous 16 KiB pages**
  (`7.375 MiB`), compared to `118` pages at `800×600`. Under prolonged interactive
  Aero Glass usage (dragging/resizing multiple glass windows of varying odd
  sizes, taskbar hover thumbnails, Aero Peek, DWM blur passes), first-fit
  allocation in the flat `pool_page_used[4096]` bitmap interleaves small resident
  surfaces (e.g., 8 window chrome/icon/thumbnail surfaces of 20–40 pages each)
  with 300–450 page free holes. When a single DWM composition batch pins those
  small surfaces AND requires a newly-resident `1728×1117` target (`472`
  contiguous pages), `pool_find_run(472)` fails even with >50 MiB total free,
  `evict_one_lru()` skips all `pinned` surfaces and returns `G7_2D_ERR_POOL_FULL`,
  and `G7SubmitCommand` silently drops the entire DWM batch while retiring the
  fence.
* **Fix**:
  Add idle-GPU, ascending-offset in-place pool compaction (`compact_pool()` in
  `g7_2d_submit.c` and `g72m_compact_pool()` in `tools/console/accel2d.inc`)
  called inside `ensure_resident()` when `evict_one_lru()` exhausts unpinned
  victims. Because compaction runs strictly before `encode_batch_ops()` (while
  `q_cp` is idle) and relocates resident slots strictly downwards
  (`new_start <= old_start`) in ascending `pool_page_start` order:
  * On non-snooping ARM64 G15C: invalidate cached old span (`g72_invalidate_cached`),
    copy strictly forward via aligned GPR `copy_bytes_to_dma()` (overlap-safe
    because `new_ptr <= old_ptr - 16384`, zero `memmove` symbol / zero FP /
    zero `stur qN`), then clean+invalidate destination (`g72_clean_invalidate_cached`)
    so zero dirty CPU cache lines remain in the pool.
  * On host Metal: ascending `memmove` on `MTLResourceStorageModeShared`.
  * Rebuild `pool_page_used[]` so all free pages form one contiguous tail run.
  External fragmentation can no longer cause `G7_2D_ERR_POOL_FULL`.

### FM-P1B-02 (CRITICAL) — KMD vs Host/Firmware 64-Slot Surface Table Desync & Permanent Slot Leak on Non-Fatal Batch Error

* **Locations**:
  * `drivers/graphics/wddm/present.inc` (`g7_2d_exec_ops` failure path)
  * `firmware/agx/present/g7_2d_submit.c` (`register_surfaces_from_batch` runs before `ensure_resident` / `encode_batch_ops`)
* **Mechanism**:
  In `g7_2d_submit_batch()`, `register_surfaces_from_batch()` inserts newly sent
  surface descriptors into the host/firmware 64-slot table `g_2d.surfaces[]`
  before `ensure_resident()` or `encode_batch_ops()` executes. If a batch fails
  non-fatally (e.g., `G7_2D_ERR_POOL_FULL`, `G7_2D_ERR_GUEST_MEM`,
  `G7_2D_ERR_CDM_OVERFLOW`), `DoneSeq` does not advance and `Status` returns to
  `IDLE`. In `present.inc`, `g7_2d_exec_ops()` sees `!retired` and exits before
  recording those `surf_id`s in `a->accel2d_slots[]`. Later, when
  `G7DestroyAllocation` runs `g7_2d_unregister()`, `g7_2d_find_slot_locked()`
  returns `-1` and never sends `G7_2D_SYNC_UNREGISTER`. The orphaned host slots
  leak permanently until `existing_used + new_ids > 64` fails every subsequent
  batch with `G7_2D_ERR_SURFACE`.
* **Fix**:
  In `present.inc` (`g7_2d_exec_ops`), whenever `!retired` and `a->accel2d` is
  still live (non-fatal rejection), send `G7_2D_SYNC_UNREGISTER` for every
  `surf_id` in `send_desc_mask` that is not tracked in `a->accel2d_slots[]`,
  maintaining a strict 1:1 invariant between KMD and host/firmware surface tables.

### FM-P1B-03 (CRITICAL) — Missing VidSch Fence Drain in `umd_map_subres`, `dxgmms1` 0x10E Lock-Order Violation Across `pfnLockCb` + `pfnEscapeCb`, and Shared-Surface Wait Loss

* **Locations**:
  * `drivers/graphics/wddm/umd_resource.inc` (`umd_map_subres`, `umd_blt_2d`, `umd_accel2d_emit_op`, `umd_accel2d_wait_alloc`)
  * `drivers/graphics/wddm/umd_raster.inc` (`umd_draw_common`)
* **Mechanism**:
  1. **Stale GPU->CPU fallback race**: `umd_map_subres()` flushes pending
     `accel2d` batches via `pfnRenderCb` (which queues DMA asynchronously in
     Win7 VidSch) and immediately calls `umd_accel2d_sync_read()` **without**
     first draining VidSch via `umd_accel2d_wait_alloc()` (unlike `G7UmdLock`
     and `umd_lock_km_alloc`). If `G7SubmitCommand` has not yet retired the GPU
     batch when `G7Escape(SYNC_READ)` runs, `SYNC_READ` reads stale pre-batch
     pixels; `pfnLockCb` then waits for `G7SubmitCommand` (which writes the new
     pixels to the GPU pool, NOT guest RAM), hands stale guest RAM to the CPU
     fallback path, and `umd_unmap_subres()` marks `CPU_DIRTY`, permanently
     clobbering GPU-rendered output.
  2. **`dxgmms1` 0x10E lock-order violation**: Both `umd_blt_2d()` and
     `umd_draw_common()` lock `dst`/`rt0` via `pfnLockCb` first, then call
     `umd_map_subres()` on `src`/`textures[]`, which invokes
     `pfnEscapeCb(HardwareAccess = 1)` while `dst`/`rt0` is held CPU-locked by
     `pfnLockCb` — violating the lock-order invariant explicitly noted in
     `umd_lock_km_alloc()` and `G7UmdLock()`.
  3. **Opened-shared `accel2d_last_dst` wait loss**: When an app submits
     `PresentToDwm` via `G7UmdBlt` -> `accel2d`, `dst_alloc` is an
     `opened_shared` handle (which cannot be locked by `pfnLockCb` in a
     non-owning process), while `src_alloc` is an owned backbuffer in the same
     DMA packet. Recording `opened_shared` as `accel2d_last_dst` causes
     `umd_accel2d_wait_idle()` (`D3DQUERYTYPE_EVENT`) to fail its fence-wait
     lock.
* **Fix**:
  * Add `umd_accel2d_prepare_cpu(dev, res, sub_idx)` (`wait_alloc` + `sync_read`)
    and `umd_map_subres_ex(..., BOOLEAN do_accel_sync)`.
  * Call `umd_accel2d_wait_alloc` before `umd_accel2d_sync_read` inside
    `umd_map_subres_ex(..., TRUE)`.
  * In `umd_blt_2d()` and `umd_draw_common()`, flush GPU and call
    `umd_accel2d_prepare_cpu()` on **all** involved KM surfaces (`dst`/`rt0` and
    `src`/active `textures[]`) **before** taking any `pfnLockCb`, then map with
    `do_accel_sync = FALSE` so zero `pfnEscapeCb` calls occur while any
    allocation is CPU-locked.
  * In `umd_accel2d_wait_alloc()`, skip `opened_shared` resources; in
    `umd_accel2d_emit_op()`, prefer an owned handle (`src_alloc`) over an
    `opened_shared` `dst_alloc` when updating `accel2d_last_dst`.

### FM-P1B-04 (HIGH) — `STAGINGSURFACE` Placed in 16 MiB BAR0 Segment 1 Under `G7_LAB_TRIANGLE`

* **Location**: `drivers/graphics/wddm/memory.inc` (`G7CreateAllocation`)
* **Mechanism**:
  At `1728×1117`, two double-buffered `SHAREDPRIMARYSURFACE` allocations use
  `14.73 MiB` (`0xEB9E00`) of the `16 MiB` BAR0 Segment 1, leaving only
  `1.27 MiB` free. In `memory.inc`, `GDISURFACE` and `SHADOWSURFACE` are placed
  in Segment 2 (128 MiB cached aperture), while `STAGINGSURFACE` falls through
  to Segment 1 with `EvictionSegmentSet = 0`. Any `1728×1117` staging surface
  (`7.36 MiB`) requested while two primaries are resident cannot fit in BAR0 and
  fails residency, even though Segment 2 fully supports `FILL`, `TRANSFER`,
  `RenderKm`, `Present`, and `accel2d` under `G7_LAB_TRIANGLE`.
* **Fix**:
  Under `#ifdef G7_LAB_TRIANGLE`, route `D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE`
  to Segment 2 (`PreferredSegment = 2, SupportedReadSegmentSet = 2,
  SupportedWriteSegmentSet = 2, Cached = 1`), keeping BAR0 exclusively for
  scanout primaries while leaving baseline `PS20=0` unchanged.

### FM-P1B-05 (HIGH) — `G7SetVidPnSourceAddress` Acquires `DISPATCH_LEVEL` Spinlock Without DIRQL Guard

* **Location**: `drivers/graphics/wddm/modes.inc` (`G7SetVidPnSourceAddress`)
* **Mechanism**:
  With `FlipCaps.FlipOnVSyncMmIo = 1` (`miniport.c:498`), Windows 7 `dxgkrnl`
  can invoke `DxgkDdiSetVidPnSourceAddress` at `DIRQL` (`> DISPATCH_LEVEL`) from
  the VSync interrupt path. Currently `G7SetVidPnSourceAddress` unconditionally
  calls `g7_2d_sync_read(a, hdr_p[9])` -> `KeAcquireSpinLock(&a->accel2d_lock)`.
  If the interrupted vCPU already holds `accel2d_lock` at `DISPATCH_LEVEL`
  (inside `g7_2d_exec_ops` during heavy Aero activity), acquiring the same
  `DISPATCH_LEVEL` spinlock at `DIRQL` self-deadlocks the vCPU (`0x101`
  `CLOCK_WATCHDOG_TIMEOUT` / IRQL violation).
* **Fix**:
  Gate `g7_2d_sync_read()` in `G7SetVidPnSourceAddress` with
  `KeGetCurrentIrql() <= DISPATCH_LEVEL`. This is strictly lossless because
  Segment 1 primaries already flush synchronously on every GPU write via
  `G7_2D_SURF_FLAG_SYNC_AFTER` (`present.inc:1187`), and Segment 2 flips flush
  in `G7SubmitCommand(batch->flip)` at `DISPATCH_LEVEL`.

---

## 3. Verified-Safe 1728×1117 & Prolonged Soak Invariants (Mathematical Proofs)

The following components were audited line-by-line and proven sound at
`1728×1117` (prime height `1117`, non-multiple of 8/16):

1. **BAR0 Double-Buffered Primary & DISPI X/Y Offset (`modes.inc`)**:
   * Surface bytes: `1728 × 1117 × 4 = 7,720,704 B` (`0x75CE00`).
   * Page-aligned Primary 1 base: `align_up(0x75CE00, 0x1000) = 0x75D000`
     (`7,720,960 B`), end `0xEB9E00` (`15,441,408 B <= 16,777,216 B`; headroom
     `1,335,808 B`).
   * `scanout()` computes `pixels = 7,720,960 / 4 = 1,930,240`,
     `y = 1,930,240 / 1728 = 1117`, `x = 1,930,240 % 1728 = 64`.
   * Max legal offset: `a->bytes - frame_bytes = 9,056,512 B` -> `y <= 1310`,
     `x <= 1727` (both fit cleanly in `USHORT`).
   * Write order `dispi(a, 8, 0); dispi(a, 9, y); if (x) dispi(a, 8, x);`
     guarantees intermediate `(0, old_y)` and `(0, y)` satisfy
     `y * 6912 + 7,720,704 <= offset + 7,720,704 <= 16 MiB`.
   * *Operational note*: On Aurora CSM (`AuroraCsmDevices.c`), `XOff == 0 && YOff == 0`
     takes the zero-copy fast path, whereas flipping to Primary 1 (`x=64, y=1117`)
     uses `RenderBuf` (`MaxFbBytes = 1920×1080×4 = 2,073,600 px >= 1,930,176 px`,
     safe when scratch suffices, though slower than zero-copy).
   * `g7_scanout_aperture()` splits `row_bytes = 6912` cleanly across 4 KiB
     aperture page boundaries via `g7_aperture_copy_out()`.
2. **Compute Shader Workgroup & Edge Bounds (`g7_2d_{blt,quad,blur8}.comp` & `g7_2d.metal`)**:
   * Local size `8 × 8 × 1`. For `1728 × 1117`: `gx = 216 × 8 = 1728` (exact),
     `gy = 140 × 8 = 1120` (3 OOB lanes `gy = 1117, 1118, 1119`).
   * All three shaders load all descriptor fields unconditionally before a single
     combined `gx >= disp_w || gy >= disp_h` early return (zero speculative
     `0x100000000` loads; zero OOB pixel reads/writes on lanes `1117..1119`).
   * `blt_linear_axis`: max `lhs = (2×1116 + 1)×4096 = 9,146,368 << UINT32_MAX`;
     `i0 <= sh - 1` and `i1 <= sh - 1` strictly clamped.
   * `quad` & `blur8` sampling: `wrap_or_clamp_coord` catches `c == 1.0` and
     float32 `-1e-9 - floor(-1e-9) == 1.0` -> `0.0`; point/linear CLAMP and WRAP
     strictly bound `y0, y1 in [0, src_h - 1]`.
   * `umd_accel2d_build_blur8_cmd`: D3D9 top-left rect `[rx0, rx1) × [ry0, ry1)`
     maps cleanly via `ceil` clamped to `[0, 1728] × [0, 1117]`; float32 UV step
     error over `1728` px is `< 3e-8` (`< 5e-5` texels).
3. **GOP Desktop Presentation (`G7PresentFrame.inc`, `g7_present.comp`, `g7_present_submit.c`)**:
   * `1728 <= 2048`, `1117 <= 1536`, `3456 <= 4096`, `2234 <= 2304`.
   * `1728 = 54 × 32` px (`6912 B % 16 == 0`), so every snapshot row is 16 B
     NEON-aligned; `g7_present_region` produces exact 2× scaling (`dst_x=0, dst_y=0`,
     `y0 = 2*first`, `y1 = 2*end`, `CopyX0 = 2*MinX`, `CopyX1 = 2*MaxX`).
   * `encode_cdm_stream`: `global_x = 3456`, `global_y = 280 × 8 = 2240` (6 OOB
     lanes `2234..2239`), guarded by `x >= dstWidth || gy >= rowCount || y >= dstHeight`.
   * `acquire_rows()` invalidates `[row_start - 1, row_end + 1)` clamped to
     `G7P_DST_SIZE` (`2235 <= 2304`), keeping partial-band guard rows coherent on
     non-snooping ARM64.
4. **UMD 16-CPU Scanline Thread-Pool Splits (`umd_raster.inc`)**:
   * `umd_raster_triangle_affine_2d`: at `height = 1117, cpu_count = 16`,
     `strip = max(1117 / 64, 16) = 17`, `bands = 66`, `extra = 15`.
   * Atomic work-stealing `y0 = InterlockedExchangeAdd(&job.next_y, 17)` emits
     disjoint bands `[0,17), [17,34), ..., [1088,1105), [1105,1117)` (clamped to
     `max_y = 1117`), then terminates when `y0 >= 1117`. Zero gaps, zero
     overlaps, zero OOB rows for `1117` and all odd heights `>= 32`.
   * SSE2 4-pixel batching uses `quads = count >> 2` + scalar tail for odd widths.
5. **Counters, Wraparound, Aperture Eviction & VidMm Coherency**:
   * WDDM DMA fence (`a->completed` in `present.inc`): ack-before-read IRQ fix +
     equality comparison (`fence != a->completed`) handles 32-bit wraparound cleanly.
   * `accel2d` sequence (`present.inc`, `G7Accel2d.inc`): both wrap `0xFFFFFFFF -> 1`.
   * `next_surf_id` (`memory.inc`): skips `0` and `0xFFFFFFFF`.
   * `G72_MAX_GENERATION = 0xFFFFFEFF`: ~4.29B batches (>99 days at 500 batches/s).
   * Segment 2 (128 MiB = 32,768 pages): `UNMAP_APERTURE_SEGMENT` calls
     `g7_2d_unmap_aperture_range()` to flush `gpu_dirty` surfaces and unregister
     before zeroing `a->aperture[]`/`a->aperture_pfn[]`.
   * `G7_2D_DESC_PAGE_BYTES` (`64 KiB`): greedy sub-batcher splits batches whose
     PFN tables + ops + descriptors exceed `65,536 B` or `64 MiB` working set;
     even the worst single op (`BLUR8` on two 16 MiB surfaces = `33,240 B`) fits
     in one 64 KiB descriptor page.
   * *Operational caveat*: `g7_2d_exec_ops` and `g7_2d_sync_op_locked` spin up
     to 5 s at `DISPATCH_LEVEL`, exceeding Windows 7's 2 s `TdrDelay` if the
     GPU ever stalls; normal batches complete in <1 ms (`AERO_NOTES.md`: `0.68 ms`
     avg on J516c).

---

## 4. Failure Modes for Standalone Interactive Soak Probe (`g7soak.c`)

Documented before implementing [g7soak.c](g7soak.c):

| ID | Failure Mode | How It Manifests | Mitigation in `g7soak.c` |
| --- | --- | --- | --- |
| FM-S01 | CRT/UCRT/optional DLL static import | Missing `api-ms-win-crt-*.dll`, `vcruntime140.dll`, or `dwmapi.dll` crashes Win7 SP1 x64 (`0xC0000135`) before logging. | Freestanding C11 (`-ffreestanding -fno-builtin /nodefaultlib /entry:entry`), zero CRT, static imports strictly `KERNEL32.dll`, `USER32.dll`, `GDI32.dll` only. Dynamically load `ntdll.dll`, `D3DKMT*`, `dxgi.dll` (from System32), `dwmapi.dll`, `d3d9.dll`, `psapi.dll`. |
| FM-S02 | Implicit `__chkstk` / `memset` / `memcpy` / `_fltused` linker errors | Large stack structs or float math break `/nodefaultlib` linking. | Put all large Win32/D3D/state structs in static `.bss`; provide `int _fltused = 1` and freestanding `memset`/`memcpy`/`memmove`; keep stack frames tiny (`< 1 KiB`). |
| FM-S03 | Hang, crash, or modal WER dialog stalling unattended runs | Hung D3D9Ex/DWM call blocks test harness indefinitely; crash pops modal dialog. | Call `SetErrorMode(SEM_FAILCRITICALERRORS \| SEM_NOGPFAULTERRORBOX \| SEM_NOOPENFILEERRORBOX)`, install `SetUnhandledExceptionFilter` emitting `G7SOAK exception ...`, and run a bounded watchdog thread (`seconds*1000 + 15000 ms`, capped at `360000 ms`) emitting `G7SOAK timeout ...`. |
| FM-S04 | COM1 serial buffer overrun | Dumping >500 B in a single burst drops lines on the physical J516c COM1 bridge (`run.cmd` rule). | Keep every `G7SOAK ...` line `<= 160` bytes, pace bursts strictly `< 500` bytes with `Sleep(40)` between multi-line bursts, flush immediately, and cap total output (`<= 4096 B`). |
| FM-S05 | Focus theft / desktop disruption / leaked windows or thumbnails | `SW_SHOW` steals focus; leaving windows or `HTHUMBNAIL`s alive leaks resources or obscures subsequent tests. | Create all windows with `WS_EX_NOACTIVATE`, show only with `SW_SHOWNOACTIVATE`, never call `SetForegroundWindow`/`MessageBox`, and deterministically unregister thumbnails, release D3D9Ex objects, destroy all windows, and unregister window classes before exit. |
| FM-S06 | False-positive glass check (occluded window or static frame) | Covered glass window reads foreground app instead of glass; single-color read misses frozen DWM. | Verify `WindowFromPoint(pt) == front` (count `occ` separately, never capture arbitrary desktop), alternate red `(255,0,0)` <-> blue `(0,0,255)` behind extended-frame glass (`MARGINS = {-1,-1,-1,-1}`), call `DwmFlush()`, and require `dr > 8 && db > 8` on every periodic probe. |
| FM-S07 | Mode mismatch or off-screen move/resize clipping bugs | Hardcoding `800×600` coordinates fails to exercise `1728×1117` edge rows/columns; moving off-screen breaks glass sampling. | Query live primary display via `EnumDisplayDevicesW`/`EnumDisplaySettingsW`, accept both `1728×1117` and `1280×1024` as qualified panel/lab modes (`mode_ok=1`, still running cleanly on other modes for diagnostics), scale trajectories and Aero Snap rects dynamically to `[0, disp_w) × [0, disp_h)`, and explicitly sweep odd/prime window dimensions (`333×217`, `641×479`, `1117×713`, `disp_w-1 × disp_h`) and right/bottom boundary positions. |
| FM-S08 | Silent VidMm, GDI, USER, kernel handle, or VA leak during soak | Gradual leaks pass short 1-frame probes (`D3DCHECK`) but exhaust handles/memory after minutes of Aero usage. | Record post-warmup baseline (`GetGuiResources(GR_GDIOBJECTS / GR_USEROBJECTS)`, `GetProcessHandleCount`, `GetProcessMemoryInfo` PrivateUsage/WorkingSet, and `VirtualQuery` committed private bytes) after cycle 1, re-sample periodically and at end-of-soak, and fail if deltas exceed strict bounded thresholds (`gdi_delta <= 8`, `user_delta <= 8`, `hdl_delta <= 16`, `mem_kb_delta <= 8192`). |
| FM-S09 | Silent D3D9Ex device loss or DWM drop mid-soak | TDR reset disables DWM or puts D3D9Ex into `D3DERR_DEVICELOST`/`DEVICEREMOVED`/`S_PRESENT_OCCLUDED` mid-soak. | Check `IDirect3DDevice9Ex_CheckDeviceState(dev, hwnd)`, `PresentEx(...) == S_OK`, `DwmIsCompositionEnabled == TRUE`, and `DwmGetColorizationColor opaque == 0` continuously throughout the soak; any loss increments failure counters and fails exit code. |
| FM-S10 | Unvalidated CLI or integer overflow on `--seconds N` | Huge `--seconds` overflows ms budget or hangs soak. | Parse `--seconds N` / `--seconds=N` / `--seconds:N` (default `20`, bounded `3..300`), plus optional `--require-panel` and `--no-glass`, rejecting malformed arguments with exit code `2`. |
