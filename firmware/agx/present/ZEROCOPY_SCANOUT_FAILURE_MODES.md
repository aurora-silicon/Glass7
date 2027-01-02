# Zero-Copy G15C Scanout Failure Model (`g7_zerocopy_present`)

Documented **before writing any code or tests** for Glass7 zero-copy scanout
(`firmware/agx/present/g7_zerocopy_present.{h,c}`,
`firmware/agx/present/G7ZeroCopyScanout.inc`, and
`firmware/agx/present/verify_zerocopy_scanout.py`), per `AGENTS.md`.

Every failure mode below must either resolve cleanly to the proven CPU BAR0
snapshot fallback path (`G7_ZC_PRESENT_SRC_FALLBACK_VA` = `0x50_0000_0000`)
before modifying GPU DMA or kicking hardware, or fail closed and latch a
terminal fault without leaking pinned surface slots, corrupting sibling VM
state, or displaying stale pixels.

---

## Architecture Summary

In the existing `VM_present` + `accel2d` pipeline on Apple M3 Max (J516c /
T6031 / G15C / HAL200):

- `g7_2d_submit.c` already lives inside `VM_present`'s exact 42/42 user UAT
  address space and submits on the exact same `q_cp` compute queue as
  `g7_present_submit.c`, keeping resident 2D/DWM surfaces in a 64 MiB
  16 KiB-aligned GPU pool at `G7_2D_POOL_VA` (`0x42_0400_0000..0x42_0800_0000`).
- Without zero-copy scanout, WDDM (`drivers/graphics/wddm/present.inc`) sets
  `G7_2D_SURF_FLAG_SYNC_AFTER` on Primary VRAM (`G7_2D_SEG_VRAM`) draws so
  `g7_2d_submit.c` performs a full `dc ivac` + GPU->CPU readback to guest BAR0
  VRAM, and `G7PresentFrame.inc` immediately snapshots BAR0 on the CPU into
  `SnapBuf` and copies it into `g7_present_submit.c`'s `src_mem`
  (`0x50_0000_0000`). At `1728x1117x32bpp`, every DWM frame pays a ~7.72 MiB
  readback + ~7.72 MiB re-upload (~15.44 MiB total CPU round-trip).
- With zero-copy scanout (`G7_2D_CAP_ZEROCOPY_SCANOUT = 1u << 4`):
  - When `accel2d` holds an up-to-date, retired, GPU-resident primary slot
    matching the active scanout GPA, byte offset (including DISPI X/Y pan),
    width, height, pitch, and 32-bpp BGRA8/XRGB8 format with **zero pending
    CPU BAR0 writes** since the last clean GPU write, `VM_present` binds
    `slot->gpu_va` directly into the 64-byte `g7_zc_present_uniform` descriptor
    block (`0x40_0000_0000`) and executes the 30-bit RGB10A2 conversion shader
    directly from the 64 MiB GPU pool.
  - Whenever ANY precondition fails (guest CPU wrote BAR0 directly, mode/stride
    changed, DISPI X/Y offset panned to an unbound region, non-32bpp/text mode,
    surface evicted, or `accel2d` inactive/faulted), `g7_zc_present_submit_frame`
    falls back atomically to `G7_ZC_PRESENT_SRC_FALLBACK_VA` (`0x50_0000_0000`)
    using the existing CPU BAR0 snapshot path.

---

## 1. Coherency & Guest CPU BAR0 Write Failures

1. **FM-ZC-01 — Stale GPU scanout after direct guest CPU BAR0 / LFB write (Win32k/GDI, cursor, BSOD, boot logo)**:
   - Windows 7 Win32k/GDI, software cursors, bugcheck screens, or early boot
     code write directly into guest BAR0 LFB (`0xE0000000..+LFB_SIZE`) without
     issuing an `accel2d` batch. If `VM_present` continues reading
     `slot->gpu_va`, the display silently drops CPU-drawn UI or freezes on a
     stale frame.
   - *Mitigation*: Maintain a monotonic `cpu_write_epoch` plus per-slot
     `cpu_dirty` and `gpu_clean_epoch` flags. Every guest BAR0 write hook
     (`g7_zc_primary_mark_cpu_dirty(ctx, gpa, bytes)`), `G7_2D_SYNC_FROM_CPU`,
     `G7_2D_SURF_FLAG_CPU_DIRTY`, or wildcard invalidation (`bytes == 0`)
     increments `cpu_write_epoch` and marks overlapping slots `cpu_dirty = 1,
     gpu_clean = 0`. `g7_zc_resolve_source()` requires `!slot->cpu_dirty &&
     slot->gpu_clean && slot->gpu_clean_epoch == ctx->cpu_write_epoch`,
     otherwise returning `G7_ZC_FB_CPU_DIRTY` and falling back immediately to
     the CPU BAR0 snapshot on the very same frame.

2. **FM-ZC-02 — False invalidation vs. partial-range overlap arithmetic overflow**:
   - A 64-bit overflow in `gpa + bytes` or `slot_gpa + slot_bytes` could either
     miss a real BAR0 overlap (producing stale frames) or fail bounds checks.
   - *Mitigation*: Use overflow-safe unsigned interval overlap (`a_size > 0 &&
     b_size > 0 && a_base <= UINT64_MAX - a_size && ...`). Treat overflow or
     `bytes == 0` conservatively as a wildcard BAR0 invalidation covering all
     bound primary slots. Non-overlapping writes to offscreen VRAM surfaces
     (e.g., cursor scratch or offscreen D3D allocations at higher VRAM offsets)
     do NOT invalidate an unaffected primary slot.

3. **FM-ZC-03 — Non-snooping Apple G15C ARM64 CPU/GPU cache incoherency**:
   - Apple M3 Max G15C does not snoop ARM64 CPU caches. The 64 MiB `accel2d`
     pool (`G7_2D_MEM_POOL`) is mapped Normal-Cached on the CPU, while
     `g7_present_submit.c`'s `params_mem` / `cdm_mem` / `src_mem` are Normal-NC
     and `dst_mem` (`G7P_MEM_READBACK`) is Normal-Cached (invalidated via
     `dc ivac` after GPU retirement).
   - *Failure vectors*:
     (a) Dirty CPU cache lines in `pool_mem` writing back over GPU-written
         primary pixels before `VM_present` reads them.
     (b) `G7PresentFrame` verifying output by reading `pool_cpu_ptr` without
         invalidating CPU cache lines first, seeing old cached pixels and
         triggering a spurious `ref-dirty` abort.
     (c) Unflushed `g7_zc_present_uniform` (`params_mem`) writes causing the
         GPU to read stale `src_gpu_va` or stale dimensions.
   - *Mitigation*: `g7_2d_submit.c` cleans+invalidates `pool_mem` on open and
     cleans via `dc cvac + dsb sy` after every CPU upload before GPU ownership;
     CPU never writes into a GPU-owned slot. Any targeted spot-check of
     `pool_cpu_ptr` must issue `dc ivac + dsb sy` strictly for the sampled
     64-byte cache lines only (never full-frame readback). `params_mem` (64 B)
     receives `agxw_boot_clean_poc + agxw_boot_barrier` and physical readback
     verification before doorbell.

4. **FM-ZC-04 — Partial GPU update on a CPU-dirty primary promoted prematurely**:
   - If BAR0 was modified on CPU (`cpu_dirty = 1`) and `accel2d` subsequently
     executes a sub-rect BLT without first uploading the CPU-dirty primary into
     the GPU pool, marking the slot GPU-clean would expose stale pixels outside
     the BLT rect.
   - *Mitigation*: `g7_2d_submit.c` guarantees `ensure_resident(slot, 1)` uploads
     any `cpu_dirty == 1` surface from guest BAR0 BEFORE encoding any op in the
     batch. `g7_zc_primary_mark_gpu_clean()` additionally rejects stale epoch
     captures (if a new CPU BAR0 write occurred *after* the batch snapshot
     epoch, `expected_cpu_epoch != ctx->cpu_write_epoch` refuses promotion and
     leaves `cpu_dirty = 1`).

5. **FM-ZC-05 — Generation / epoch counter wraparound (ABA hazard)**:
   - A 32-bit epoch wrapping around could collide with an old cached binding.
   - *Mitigation*: Use 64-bit monotonic counters (`uint64_t`) for
     `cpu_write_epoch`, `gpu_clean_epoch`, `gpu_gen_epoch`, and `gpu_fence_seq`,
     starting at `1` (`0` reserved as "unassigned/wildcard").

---

## 2. Synchronization, GPU Fence Ordering & Shared-VM Failures

6. **FM-ZC-06 — Missing `accel2d` write -> `VM_present` read fence / barrier ordering**:
   - On G15C, `accel2d` writes the primary surface into `G7_2D_POOL_VA` on `q_cp`
     and `VM_present` reads that exact `slot->gpu_va` on `q_cp`. If `VM_present`
     kicks before `accel2d`'s last write batch to `slot` has retired (or without
     a `0x600215fe` strong-wide compute hazard barrier separating producer and
     consumer in a combined stream), `VM_present` reads torn or old pixels from
     L2/SLC.
   - *Mitigation*: Every `g7_zc_primary_mark_gpu_clean()` records the exact
     retired `gpu_fence_seq` of the producer `accel2d` batch. Before binding
     `slot->gpu_va`, `g7_zc_present_submit_frame()` invokes
     `ops->wait_accel2d_fence(ops_ctx, slot->gpu_fence_seq, &observed_seq)` and
     verifies `rc == 0 && observed_seq >= slot->gpu_fence_seq`, incrementing
     `stats.barrier_waits`. In standalone/synchronous `q_cp`, this confirms
     `job->inflight_count == 0 && agxw_g15_job_retirement_proven(job)` plus
     `G7_2D_SHADER_CDM_BARRIER` (`0x600215fe`) was emitted at the end of the
     producer CDM stream. If the fence wait fails or returns an older sequence,
     zero-copy is refused (`G7_ZC_FB_BARRIER_FAILED`) and falls back safely.

7. **FM-ZC-07 — Dual-VM `g7_agx_shared_job` handoff hazard (`VM_render` interleaved between `accel2d` and `VM_present`)**:
   - In Mode 6 (combined desktop + native triangles), `VM_render` may switch
     TTBAT[ctx] to its own 42/42 UAT and execute a TA+FS pass between an
     `accel2d` batch and the following `VM_present`.
   - *Mitigation*: `VM_present` and `accel2d` share the SAME `G7_AGX_SHARED_ROLE_PRESENT`
     UAT (`g_psub.user_vm`). `g7_present_submit` / `g7_zc_present_submit_frame`
     always acquires `g7_agx_shared_job_acquire(shared, G7_AGX_SHARED_ROLE_PRESENT)`
     (executing `agxw_g15_job_handoff_fast()` + Peterson-locked TTBAT replace +
     ASID TLBI) before kicking `q_cp`, guaranteeing `G7_2D_POOL_VA` PTEs are
     active and TLB-coherent before the present shader loads `slot->gpu_va`.

8. **FM-ZC-08 — Multi-vCPU AP vs. BSP race on BAR0 or `CsmDevLock`**:
   - Guest AP vCPUs can write BAR0 or ring BAR2 `accel2d` doorbells while BSP
     runs `G7PresentFrame`. Calling GPU APIs from an AP or holding `CsmDevLock`
     across GPU submission causes deadlocks or memory corruption.
   - *Mitigation*: `G7ZeroCopyScanout.inc` enforces `CsmGetVcpuId() == 0u` on
     all GPU/zero-copy present paths, snapshots BAR0 dirty epoch with acquire
     semantics before releasing `CsmDevLock`, and never executes GPU work while
     holding `CsmDevLock`.

---

## 3. Resolution, Odd-Height (`1728x1117`), Pitch & Dirty-Band Failures

9. **FM-ZC-09 — Odd, non-8-aligned, non-16-aligned height (`1728x1117`) OOB workgroup lanes**:
   - J516c's 16" native logical mode `1728x1117` has `1117 % 8 == 5` and
     `1117 % 16 == 13`. An `8x8` compute workgroup covering the bottom strip
     launches threads for `y = 1117, 1118, 1119`. Additionally, `1728 * 1117 *
     4 = 7,720,704` bytes = `471.234` 16 KiB pages (allocated as 472 pages =
     `7,733,248` bytes), leaving only `12,544` bytes (< 2 rows!) of tail inside
     the final 16 KiB page before the next pool slot or unmapped guard page.
   - *Failure vector*: Any off-by-one in `row_count`, `first_row`, or shader
     bounds check reads row `1117+` across the page boundary into an adjacent
     surface or unmapped guard page -> immediate GMMU page fault, or corrupts
     the sentinel row below the panel in `dst_mem`.
   - *Mitigation*:
     - Strictly clamp dirty bands `[first_row, end_row)` via
       `g7_zc_clamp_dirty_band()` so `0 <= first_row < end_row <= src_height`
       (e.g., an 8- or 16-row tile `[1104, 1120)` clamps cleanly to
       `[1104, 1117)` and increments `stats.dirty_band_clamps`).
     - Verify `g7_present_region()` returns `first_row + row_count <= dst_height`
       and `row_count > 0`.
     - Verify `pool_page_count * 16384 >= height * pitch_bytes` (exact ceil
       page coverage, e.g. `>= 472` pages for `1728x1117x6912`).
     - E2E test explicitly guards row `1117` (and `1118..1120`) in both source
       pool and destination buffer with poison sentinels.

10. **FM-ZC-10 — Byte pitch vs. pixel pitch unit confusion (`accel2d` bytes vs. `g7_present` pixels)**:
    - `G7_2D_SURF_DESC.pitch` is in **bytes** (`1280*4 = 5120`, `1728*4 = 6912`,
      `1920*4 = 7680`), whereas `struct g7_present.src_pitch` is in **pixels**
      (`1280`, `1728`, `1920`). Passing byte pitch into `g7_present` reads 4x
      past the end of the surface and immediately faults the GMMU.
    - *Mitigation*: Require `(pitch_bytes & 3u) == 0u`, `pitch_bytes >= width *
      4u`, and convert strictly via `src_pitch_px = pitch_bytes >> 2`. Reject
      any surface whose `src_pitch_px > G7_ZC_MAX_SRC_PITCH_PX` or whose
      `(uint64_t)height * pitch_bytes > G7_2D_MAX_SURF_BYTES` (16 MiB).

11. **FM-ZC-11 — Padded stride (`pitch_bytes > width * 4`) mismatch between CPU snapshot and GPU pool**:
    - `G7PresentFrame.inc` repacks CPU snapshots tightly (`src_pitch = width`),
      whereas GPU-resident surfaces may carry aligned row padding (e.g.,
      `width = 1728`, `pitch_bytes = 7168` -> `1792` pixels).
    - *Mitigation*: Pass `slot->pitch_bytes >> 2` directly as `src_pitch` in
      `struct g7_present` when zero-copy is active, and `query->cpu_pitch_px`
      when falling back to CPU snapshot. Verify `src_bytes` covers full
      `height * pitch_bytes` (including padding) before binding.

12. **FM-ZC-12 — Resolution scaling & downscale refusal (`1280x1024`, `1728x1117`, `1920x1080`)**:
    - `g7_present_region()` refuses downscaling (`w > panel_w || h > panel_h`,
      such as `1920x1080` guest on a `1728x1117` panel) and enforces aspect-
      preserving centered letterboxing (`1280x1024` -> `1396x1117` at `dst_x =
      166` on `1728x1117`; `1920x1080` -> `2560x1440` at `dst_y = 80` on
      `2560x1600`).
    - *Mitigation*: Pre-validate `g7_present_region()` before pinning or
      touching GPU state; on refusal return `G7_ZC_FB_DOWNSCALE_OR_BOUNDS`
      cleanly without faulting the GPU lifecycle.

---

## 4. DISPI Pan-Offset, Mode Switch & Double-Buffered Flip Failures

13. **FM-ZC-13 — Unhandled DISPI `X_OFFSET` / `Y_OFFSET` panning (`BgaRegs[8]`, `BgaRegs[9]`)**:
    - WDDM flips primaries via `DxgkDdiSetVidPnSourceAddress` -> `scanout()`
      in `modes.inc`, writing `BgaRegs[8] = X_OFFSET` and `BgaRegs[9] =
      Y_OFFSET` where `scanout_byte_offset = (YOff * VirtW + XOff) * 4`.
    - If `VM_present` ignores DISPI pan registers and keeps reading VRAM offset
      `0`, flipped frames never appear or panned views show the wrong region.
    - *Mitigation*: Compute `effective_byte_offset = ((uint64_t)dispi_y_offset
      * virt_width + dispi_x_offset) * 4` using 64-bit overflow-checked math
      (requiring `virt_width >= width` and `effective_byte_offset <= UINT32_MAX`).
      Match `(primary_gpa, effective_byte_offset)` against bound slots:
      - If a multi-buffered primary (e.g., Flip Buffer B at `YOff = 1024`) IS
        bound at that exact `byte_offset` with matching geometry and clean GPU
        state, zero-copy seamlessly switches to Buffer B's `slot->gpu_va`!
      - If `XOff != 0` or `YOff` pans to any unbound sub-row or unaligned
        offset, `g7_zc_resolve_source()` returns `G7_ZC_FB_OFFSET_MISMATCH` and
        falls back cleanly to CPU scanout.

14. **FM-ZC-14 — VBE mode switch, Bpp change (8/15/16/24 bpp), or text mode transition**:
    - Switching from 32-bpp desktop to 16-bpp, 24-bpp, planar VGA, or text mode
      invalidates the primary surface format and stride.
    - *Mitigation*: Require `vbe_enabled != 0`, `bpp == 32u`, and `format` in
      `{G7_ZC_FMT_X8R8G8B8, G7_ZC_FMT_A8R8G8B8}`. Any mismatch returns
      `G7_ZC_FB_FORMAT_UNSUPPORTED` or `G7_ZC_FB_GEOM_MISMATCH` and falls back
      without aborting the GPU. On mode switch, `G7ZeroCopyOnVbeModeOrPanChange`
      marks all previously bound primary slots dirty so stale old-mode pool
      buffers can never be re-used if the guest switches back.

---

## 5. LRU Eviction Pin/Unpin & Surface Pool Aliasing Failures

15. **FM-ZC-15 — Use-after-evict: `evict_one_lru()` or `G7_2D_SYNC_UNREGISTER` reclaims active primary while present is in flight**:
    - If `accel2d` evicts or reallocates the primary's pool pages while
      `VM_present` holds `slot->gpu_va`, the compute shader reads overwritten
      texture data or unmapped memory.
    - *Mitigation*:
      - `g7_zc_present_submit_frame()` atomically increments `slot->pin_count`
        AND calls optional `ops->pin_accel2d_slot(ctx, surf_id, 1)` BEFORE
        issuing the GPU submit, and decrements `slot->pin_count` + calls
        `ops->pin_accel2d_slot(ctx, surf_id, 0)` on EVERY exit path (success or
        error).
      - `g7_zc_primary_can_evict(ctx, surf_id)` returns `0` whenever
        `pin_count > 0`.
      - `g7_zc_primary_evict_notify(ctx, surf_id)` returns `G7_ZC_ERR_PINNED`
        and increments `stats.evictions_blocked` if `pin_count > 0`.
      - Re-binding a pinned `surf_id` with different `gpu_va` or geometry also
        returns `G7_ZC_ERR_PINNED`.

16. **FM-ZC-16 — Pin count leak on submit error or overflow**:
    - Failing to unpin on an error path permanently locks up to 16 MiB of the
      64 MiB `accel2d` pool, causing `G7_2D_ERR_POOL_FULL`.
    - *Mitigation*: Guard `pin_count < UINT32_MAX`, use a single unified unpin
      epilogue in `g7_zc_present_submit_frame()`, and explicitly test error-path
      unpinning in `verify_zerocopy_scanout.py`.

17. **FM-ZC-17 — Invalid, misaligned, or aliasing `slot->gpu_va` bound into `g7_present` uniform table**:
    - A corrupt `gpu_va` pointing at `0x100000000` (unmapped Vulkan zero page),
      outside `[G7_2D_POOL_VA, G7_2D_POOL_VA + G7_2D_POOL_SIZE)`, overlapping
      `G7P_DST_VA` (`0x60_0000_0000`), `G7P_PARAMS_VA` (`0x40_0000_0000`), or
      `G7P_CDM_VA` (`0x40_0010_0000`), or extending past the pool end would
      cause an immediate GMMU fault or destination corruption.
    - *Mitigation*: Validate at BOTH `g7_zc_primary_bind()` AND
      `g7_zc_resolve_source()`:
      - `gpu_va` is 16 KiB aligned (`(gpu_va & 0x3FFFULL) == 0`)
      - `gpu_va == G7_ZC_POOL_VA_BASE + (uint64_t)pool_page_start * 16384`
      - `pool_page_count > 0` and `pool_page_start + pool_page_count <= 4096`
      - `(uint64_t)pool_page_count * 16384 >= (uint64_t)height * pitch_bytes`
      - Zero overlap with `G7_ZC_PRESENT_PARAMS_VA`, `G7_ZC_PRESENT_SRC_FALLBACK_VA`,
        `G7_ZC_PRESENT_DST_VA`, and `0x100000000ULL`.

---

## 6. Fault Isolation, Verification & Freestanding ARM64 Codegen Failures

18. **FM-ZC-18 — Fault propagation / stuck zero-copy after `accel2d` or `VM_present` fault**:
    - If `accel2d` faults (`G7_2D_STATUS_FAULT`), `VM_present` must never read
      partially written or unmapped pool slots.
    - *Mitigation*: Check `ctx->faulted` and optional `ops->is_accel2d_healthy()`
      before every resolve; latch `ctx->faulted = 1` on `g7_zc_mark_faulted()`
      or fatal GPU submit error; clear `G7_2D_CAP_ZEROCOPY_SCANOUT` on abort;
      allow CPU BAR0 fallback when only `accel2d` is disabled/unhealthy while
      `VM_present` remains live, and abort both when `VM_present` itself faults.

19. **FM-ZC-19 — Re-introducing full-frame CPU readback during `G7PresentFrame` verification**:
    - `G7PresentFrame.inc` normally verifies `Result` against `SnapBuf`. If
      zero-copy populated `SnapBuf` from `pool_cpu_ptr`, all 7.7 MiB savings
      would be lost.
    - *Mitigation*: Provide `g7_zc_verify_spot_pixels()` which validates only a
      bounded set of corner, center, edge, and rotating sample pixels directly
      against `pool_cpu_ptr` (invalidating only those sampled 64-byte cache
      lines via `dc ivac` on ARM64) plus `dst_mem` border/band guards — O(1)
      cache lines (< 4 KiB) per frame instead of 7.72 MiB!

20. **FM-ZC-20 — Freestanding ARM64 UEFI ABI / codegen violations (`_fltused`, `__chkstk`, `stur qN`, libc imports)**:
    - Any floating-point operation drags in `_fltused`; stack frames >= 4 KiB
      emit `__chkstk`; unaligned 128-bit stores emit `stur qN` (rejected by
      `compose.py`'s `audit_objects()`).
    - *Mitigation*: Implement `g7_zerocopy_present.{h,c}` in strict freestanding
      C11 with zero floating point, zero `<string.h>`/libc calls, small stack
      frames (< 512 B), and static `.bss` state in `G7ZeroCopyScanout.inc`.
      Audit the real `--target=aarch64-windows-msvc -ffreestanding -O2
      -mstrict-align -Wall -Wextra -Werror` COFF object with `llvm-nm`,
      `llvm-readobj`, and `llvm-objdump` inside `verify_zerocopy_scanout.py`.

---

## 7. Qualification Boundary

Wave 1 offline E2E (`verify_zerocopy_scanout.py`, `executed_on_device: false`)
proves:
1. Real freestanding ARM64 COFF compilation and binary audit of
   `g7_zerocopy_present.c` and `G7ZeroCopyScanout.inc` (zero libc imports, zero
   `_fltused`, zero `__chkstk`, zero `stur qN`, zero FP instructions,
   bit-identical reproducible build).
2. Host E2E execution (`<OUT_DIR>/e2e_zerocopy`) of the real
   `g7_zerocopy_present.c` state machine, uniform encoder, dirty-band clamper,
   LRU pin guard, fence ordering, and `G7ZeroCopyScanout.inc` BSP glue driving
   a pixel-exact `g7_present` 8x8 compute model across `1280x1024`, `1728x1117`
   (packed & padded pitch, full & clamped partial bands), `1920x1080`, CPU-dirty
   fallback/re-promotion, mode/stride changes, DISPI X/Y panning & flip, LRU
   eviction pin safety, and fault injection — matching the independent CPU
   snapshot reference bit-for-bit on every panel pixel.

Wave 2 integration (not modified in Wave 1) wires `g7_present.comp` v2 to load
`src_gpu_va` from `PresentParams+0x28`, hooks `G7ZeroCopyScanout.inc` into
`G7Accel2dService.inc` / `G7PresentFrame.inc` / `AuroraCsmDevices.c`, removes
`G7_2D_SURF_FLAG_SYNC_AFTER` on Primary VRAM draws in `present.inc` when
`G7_2D_CAP_ZEROCOPY_SCANOUT` is advertised, and qualifies on live J516c silicon.

---

## 8. Direct Zero-Copy DCP Scanout, Hardware Cursor & RAM-Status Failure Modes

21. **FM-DCP-01 — Unaligned LFB (`M->Vram`) or Cursor Slab PA rejected by DCP DART `dart_map()`**:
    - Apple Silicon DCP DART requires 16 KiB (`0x4000`) alignment for all mapped
      arenas (`Arena 0 = M->Vram`, `Arena 1 = g_2d.pool_mem`, `Arena 2 = Cursor
      Slab`). UEFI `AllocatePages` only guarantees 4 KiB alignment.
    - *Mitigation*: Over-allocate `M->Vram` by `+12 KiB` (`0x3000`) and align
      `VramAddr` up to 16 KiB (preserving `VramRawAddr`/`VramRawBytes` for
      `FreePages`). Validate every Arena 2 guest cursor slab GPA is 16 KiB
      aligned, spans 32 contiguous 4 KiB guest RAM pages (128 KiB), and maps
      to a 16 KiB-aligned host physical address before calling
      `OP_DISPLAY_MAP_ARENA`. Fail closed on any alignment or mapping error.

22. **FM-DCP-02 — DCP scaler panic on `< 32x32` rect, `> 4.0x` upscale, `< 0.5x` downscale, or notch/panel overflow**:
    - Apple DCP hardware panics or drops output if `pri_dst` or `cur_dst` is
      smaller than `32x32`, exceeds panel bounds, or requests a scale factor
      outside `[min_scale_q8, max_scale_q8]` (`[0.5x, 4.0x]`).
    - *Mitigation*: `g7_dcp_compute_primary_dst()` routes full-panel aspect
      modes (`panel_w x panel_h` or `(panel_w/2) x (panel_h/2)`) to
      `{0, 0, panel_w, panel_h}` and all other modes strictly below the notch
      (`{0, notch_rows, panel_w, panel_h - notch_rows}`), clamping scale
      strictly inside `[min_scale_q8, max_scale_q8]` and rejecting `< 32x32`
      so the caller fails closed to GOP fallback.

23. **FM-DCP-03 — Layer-1/3 hardware cursor panic at screen edges, negative coordinates, or small glyphs**:
    - Dragging a 1x1..64x64 cursor to negative coordinates (`x = -63`) or
      right/bottom edges (`x = pri_w - 1`) clips the visible glyph below 32 px;
      naive `ceil(x1*S) - floor(x0*S)` rounding near `4.0x` can overshoot `4.0x`
      by 1 px and crash DCP.
    - *Mitigation*: Place glyphs at `(32, 32)` inside a 128x128 transparent
      padded canvas (`512 B` stride, 2 x 64 KiB double-buffered slots in Arena 2).
      `g7_dcp_compute_cursor_geom()` shifts `cur_src` into the transparent
      padding to keep `cur_src >= 32x32` inside `[0, 128]^2`, computes `cur_dst`
      with scale-clamped width/height strictly inside `pri_dst`, and verifies
      all bounds/scale invariants — hiding the cursor (`cur_visible = 0`)
      whenever clipped empty or unsatisfiable.

24. **FM-DCP-04 — Cursor-only kick stalling behind full primary commits or marking primary dirty**:
    - Setting `M->Vga.Dirty = CSM_TRUE` on `G7_CUR_REG_KICK` forces redundant
      full-frame primary scans/commits on every mouse move.
    - *Mitigation*: `G7_CUR_REG_KICK` sets ONLY `M->Vga.CurDirty = 1` (never
      `Vga.Dirty`) and wakes BSP service so `G7DisplayPromotionPoll()` issues
      an immediate `G7_DCP_COMMIT_CUR_UPD`-only `OP_DISPLAY_COMMIT` (adding
      `CURSOR_CLEAN` only when W1S `G7_CUR_CTRL_SHAPE_DIRTY` is set).

25. **FM-DCP-05 — Shutdown / BSOD / GPU abort leaving DCP scanning unmapped or stale guest LFB instead of `/vram` L10R GOP**:
    - *Mitigation*: `G7PresentAbort()` and every Direct DCP fail-closed path
      submit `G7_DCP_COMMIT_RESTORE_GOP | G7_DCP_COMMIT_SYNC_WAIT` before
      tearing down AGX or returning to UEFI GOP.

26. **FM-DCP-06 — 1,000 Hz dirty-present storm and VSync phase beat judder**:
    - Unconditional `NowNs - LastPresentNs >= 1ms` on `Vga.Dirty` hammers
      `PresentFb` mid-frame during CPU GDI/VRAM writes.
    - *Mitigation*: Gate low-latency immediate present (`>= 2 ms` cooldown)
      strictly on explicit `DispFlipPending` (WDDM flip / DISPI pan / retired
      accel2d primary batch), keep ordinary `Vga.Dirty` paced at `kFrameIntervalNs`
      / VSync edges, and phase-lock `VgaWddmTick()` to physical DCP `D594`
      timestamps from `OP_DISPLAY_VSYNC_INFO` with a `±1.5 ms` per-frame slew clamp.

27. **FM-DCP-07 — RAM-resident completion status race or stale `IDLE` read (`+0xFF00..+0xFF08`)**:
    - Guest polling RAM `+0xFF00` (`DoneSeq`) / `+0xFF04` (`Status`) / `+0xFF08`
      (`LastErr`) eliminates BAR2 MMIO HWMMU bail storms, but could see stale
      `IDLE` immediately after doorbell or torn `DoneSeq`/`Status` on completion,
      or hang forever on GPU abort.
    - *Mitigation*: Synchronously write `PENDING`/`BUSY` to `RAM[+0xFF04]` on
      doorbell (when ring length does not overlap `+0xFF00`), write `LastErr`
      and `DoneSeq`, emit `dmb ishst`, then store `Status` with `__ATOMIC_RELEASE`
      BEFORE updating BAR2 on every completion, soft-reject, reset, and abort.
      Use disjoint cap bits `G7_2D_CAP_RAM_STATUS = (1u << 6)` and
      `G7_3D_CAP_RAM_STATUS = (1u << 9)` (preserving `SM3_DYNAMIC = BIT7` and
      `SHARED_VM_WITH_2D = BIT8`).

28. **FM-DCP-08 — Stale UAT validation skip after remap or dual-VM switch**:
    - Skipping per-frame `agxw_g15_job_check_compute_vm()` + physical readback
      checks on steady-state UAT removes redundant CPU overhead, but must never
      mask a fresh open, GOP UAT remap, or `VM_render <-> VM_present` switch.
    - *Mitigation*: Maintain `steady_vm_verified` in both `g7_present_submit.c`
      and `g7_2d_submit.c`, cleared on open, `g7_present_submit_map_gop()` UAT
      remap, and any `g7_agx_shared_job` role handoff.
