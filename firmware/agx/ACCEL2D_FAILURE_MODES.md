# G15C + Metal 2D/Quad GPU Offload Failure Model (`accel2d`)

Documented before writing any code or tests for the Glass7 2D/Quad/Blur8 GPU
offload foundation (`drivers/graphics/wddm/accel2d_abi.h`,
`firmware/agx/present/g7_2d_*.comp`, `firmware/agx/present/compile_2d.py`,
`firmware/agx/present/g7_2d_submit.{h,c}`, `tools/console/g7_2d.metal`, and
`tools/console/accel2d.inc`), per `AGENTS.md`.

Every failure mode below must fail closed before mutating GPU memory, before
modifying `VM_present` UAT tables, before writing a HAL200 CDM stream or
ringing a `q_cp` doorbell, or before reporting a batch retirement or pass.

## Architecture Summary

The 2D offload engine executes batches of up to 256 D3D9/DWM operations
(`G7_2D_OP_BLT`, `G7_2D_OP_QUAD2D`, `G7_2D_OP_BLUR8`) asynchronously from guest
WDDM/UMD over a 64 KiB guest descriptor page (`G7_2D_DESC_PAGE`) registered via
private BAR2 MMIO registers `+0x610..0x63C` (disjoint from WDDM IRQ
`+0x600..0x60C` and Triangle V3 `+0x640..0xFFF`).

Two 1:1 backends execute the identical wire ABI, validation rules, surface
cache semantics, overlap staging, and pixel math:

1. **Native Apple M3 Max G15C backend (`g7_2d_submit.{h,c}` + `g7_2d_shaders.h`)**:
   - Attaches to `VM_present` (sharing the single-context `g7_agx_shared_job`
     or standalone `g7_present_submit` `q_cp` compute queue).
   - Maps 6 guarded, non-overlapping spans inside `VM_present`'s 42/42 user UAT
     without colliding with `g7_present` (`0x40..0x60`, `0x100_0000_0000`,
     `0x100_0010_0000`) or KMD holes:
     - `G7_2D_DESC_VA`     (`0x42_0000_0000`, 256 KiB, GPU-RO): 512 × 512 B GPU descriptors
     - `G7_2D_CDM_VA`      (`0x42_0010_0000`,  64 KiB, GPU-RO): multi-op HAL200 CDM stream
     - `G7_2D_SCRATCH_VA`  (`0x42_0200_0000`,  16 MiB, GPU-RW): `src == dst` staging surface
     - `G7_2D_POOL_VA`     (`0x42_0400_0000`,  64 MiB, GPU-RW): 16 KiB-aligned GPU surface pool
     - `G7_2D_USC_CODE_VA` (`0x100_0020_0000`,  64 KiB, GPU-RO): 3 AGX3B shader containers
     - `G7_2D_IOTO_VA`     (`0x100_0030_0000`, 128 KiB, GPU-RO): 512 × 256 B per-dispatch patched IOTO programs
   - Uses Mesa AGX3B `patchable = true` single-range IOTO uniform loading
     (`u0..u3` = 64-bit `desc_va`) so independent dispatches in a single 64 KiB
     HAL200 CDM stream can execute concurrently without mutable global cursors,
     while dependent/overlapping dispatches are ordered by `0x600215fe`
     strong-wide barriers and terminated by `0x40000000`.
   - Maintains explicit non-snooping ARM64 cache coherency (`dc cvac` + `dsb sy`
     on CPU->GPU upload, `dc ivac` + `dsb sy` on GPU->CPU readback) for the
     cached 64 MiB surface pool.
2. **Host macOS Metal backend (`tools/console/g7_2d.metal` + `tools/console/accel2d.inc`)**:
   - Compiles the exact 1:1 MSL compute kernels (`g7_2d_blt`, `g7_2d_quad`,
     `g7_2d_blur8`) onto the host Apple Silicon Metal GPU using
     `MTLResourceStorageModeShared` 64 MiB pool + 16 MiB scratch buffers and the
     exact same validation, lazy sync, LRU eviction, and `src == dst` staging.

---

## 1. Shared Wire ABI & Register Validation Failures

1. **FM-2D-01 — BAR2 register overlap with WDDM IRQ or Triangle V3**:
   - Any register below `0x610` collides with WDDM IRQ/Fence (`0x600..0x60C`);
     any register at or above `0x640` collides with Triangle V3 (`G7_TRI_BASE`).
   - *Mitigation*: Enforce `_Static_assert(G7_2D_REG_BASE == 0x610u &&
     G7_2D_REG_END == 0x63Cu && G7_2D_REG_END < 0x640u)` in `accel2d_abi.h`.
2. **FM-2D-02 — Struct layout / ABI skew across MSVC WDK, freestanding ARM64, ObjC, and Metal**:
   - Implicit padding, `float` ABI usage in `-mno-sse` kernel mode or
     freestanding ARM64 (`_fltused`), or misaligned fields silently corrupt
     commands across guest/host boundaries.
   - *Mitigation*: Store all wire floats as `uint32_t` IEEE-754 binary32 bit
     patterns (`*_bits`), align every struct explicitly to 8/16 bytes, and lock
     every struct size and critical offset with `_Static_assert`.
3. **FM-2D-03 — Malformed batch header, out-of-bounds offsets, or integer overflow**:
   - `magic != G7_2D_ID`, `abi_version != G7_2D_ABI_VERSION`, `total_bytes >
     65536`, `op_count > 256`, `surf_count > 64`, unaligned `surf_offset` /
     `op_offset` / `pfn_table_offset`, or overlapping/truncated command spans
     could trigger OOB reads in firmware or host.
   - *Mitigation*: Validate every offset/count using overflow-safe subtraction
     before mutating any surface state or GPU DMA; reject with `G7_2D_ERR_BATCH`
     and leave `done_seq` unchanged.
4. **FM-2D-04 — Invalid surface geometry, pitch, format, segment, or PFN span**:
   - `surf_id == 0`, `width == 0 || width > 4096`, `height == 0 || height > 4096`,
     `pitch < width * 4`, `(pitch & 3) != 0`, `pitch > 16384`, `height * pitch >
     16 MiB`, unknown `format` (not X8R8G8B8/A8R8G8B8), unknown `seg`,
     `byte_offset >= 4096` or misaligned, or insufficient `pfn_count` to cover
     `byte_offset + height * pitch` could cause GPU or host OOB access.
   - *Mitigation*: Fail closed with `G7_2D_ERR_SURFACE` before allocating pool
     memory or reading guest pages.
5. **FM-2D-05 — Invalid op rects, OOB coordinates, unknown opcode/mode/blend/filter, or NaN/Inf float bits**:
   - Inverted rects (`x1 <= x0` or `y1 <= y0`), negative or out-of-bounds
     `src_rect` relative to `src_surf`, `dst_rect` outside `dst_surf` (for BLT),
     negative `clip_rect` or empty/inverted rects, invalid `mode`/`filter`/
     `addr_u`/`addr_v`/`blend`, `force_a` outside `[-1, 255]`, `mul_rgba` > 256,
     or NaN/Inf float bits (`(bits & 0x7F800000u) == 0x7F800000u`) in vertex
     coords, UVs, blur steps, tap offsets, weights, or constant add.
   - *Mitigation*: Validate every op in the entire batch BEFORE executing op 0
     (atomic batch admission). Reject NaN/Inf using pure integer bitmasks.
6. **FM-2D-06 — Unregistered or mismatched surface IDs in an op**:
   - Referencing an unknown `dst_surf_id`, or unknown `src_surf_id` on any op
     that reads a source surface (`BLT`, `BLUR8`, or `QUAD2D` with `TEX` /
     `TEX_MUL`), must fail closed with `G7_2D_ERR_UNKNOWN_SURF` before touching
     GPU hardware.

---

## 2. Offline Mesa AGX3B Shader Compilation & Codegen Failures

7. **FM-2D-07 — Speculative load redirection to Vulkan zero page (`0x100000000`)**:
   - Mesa's AGX3 load-flattening pass redirects conditionally guarded loads to
     `0x100000000`, which freestanding firmware VMs keep unmapped as a guard
     page, causing an immediate GMMU page fault on live J516c silicon.
   - *Mitigation*: Load all descriptor fields unconditionally at the top of
     `main()` before a single combined bounds guard; disassemble every
     compiled AGX3B shader through `AGX3b.xml` in `compile_2d.py` and fail the
     build if `0x100000000` / `100000000` appears anywhere in the disassembly.
8. **FM-2D-08 — Unexpected shader resource usage (scratch, preamble, sampler heap, rodata, threadgroup memory)**:
   - Any non-zero `scratch_size`, `agx3_spectpr_scratch_size`, `local_size`,
     `rodata.size_16`, `has_preamble`, `uses_txf`, `uses_sampler_heap`,
     `uses_resource_info_query`, or `uses_ray_traversal` breaks the freestanding
     no-heap / no-scratch compute contract.
   - *Mitigation*: Compile with `no_preamble = true, has_scratch = false,
     promote_constants = false`, and fail closed in `g7_2d_compiler.c` +
     `compile_2d.py` if any of these fields is nonzero.
9. **FM-2D-09 — USC code budget overflow or alignment violation**:
   - All 3 AGX3B shader containers (`blt`, `quad`, `blur8`) must fit within the
     48 KiB budget (leaving full 16 KiB headroom inside a 64 KiB `USC_CODE`
     window alongside `g7_present`), with every container entry and IOTO program
     strictly 64-byte aligned.
   - *Mitigation*: Assert `total_code_bytes <= 48 KiB`, 64-byte entry alignment,
     and valid AGX3B stop instruction (`0x0000000e`) + zero tail padding in
     `compile_2d.py`.
10. **FM-2D-10 — Broken patchable IOTO relocation or LDIMM encoding drift**:
    - If Mesa's `patchable = true` IOTO generator emits != 1 relocation, or
      `low_length != 8 || high_length != 8`, or runtime patching diverges from
      Mesa's direct IOTO encoder by even 1 bit, the GPU reads uniforms from the
      wrong address and faults or corrupts pixels.
    - *Mitigation*: Assert `relocation_count == 1 && low_length == 8 &&
      high_length == 8` in `g7_2d_compiler.c`, and prove byte-for-byte identity
      between `patch_ioto(template, addr)` and direct Mesa generation across
      multiple slot indices (`0, 1, 7, 255, 511`) during compilation.
11. **FM-2D-11 — Non-deterministic shader header generation**:
    - Embedded timestamps, absolute paths, or uninitialized padding bytes break
      reproducible builds and digest pinning.
    - *Mitigation*: Zero all output buffers before packing, emit deterministic
      C arrays only, and verify byte-identical SHA-256 across two clean runs of
      `compile_2d.py`.
12. **FM-2D-12 — Invalid SPIR-V or wrong local workgroup geometry**:
    - Any local workgroup size other than `8x8x1` breaks grid dispatch math.
    - *Mitigation*: Validate every `.spv` with `spirv-val --target-env vulkan1.2`
      and assert `workgroup_size == {8, 8, 1}` in `g7_2d_compiler.c`.

---

## 3. G15C `VM_present` UAT, Surface Pool, Scratch & Coherency Failures

13. **FM-2D-13 — UAT mapping slot or page-table exhaustion in `VM_present`**:
    - `agxw_kernel_uat_mapper` caps `AGXW_KERNEL_UAT_MAX_MAPPINGS = 512` and
      `AGXW_KERNEL_UAT_MAX_TABLES = 256`. `agxw_g15_job` uses 464 records and
      `g7_present_submit` uses 16 (480 total), leaving 32 records.
    - *Mitigation*: Map the 64 MiB pool in 16 MiB (1024-page) chunks (4 records)
      and the remaining 5 spans in 1 record each (9 new records total -> 489 <=
      512). Place data spans in the existing `0x40_0000_0000` 64 GiB L2 block
      and code/IOTO spans in the existing `0x100_0000_0000` 32 MiB L3 block
      (only 4 new L3 tables total).
14. **FM-2D-14 — Physical DRAM / CPU VA aliasing with `g7_present`, `g7_render`, UAT roots, or firmware carveouts**:
    - Overlapping any 2D span with existing buffers or iBoot carveouts corrupts
      sibling engines or RTKit.
    - *Mitigation*: Check pairwise PA/CPU/VA disjointness against all 6 2D
      spans, all `boot->config.regions`, `g15c_text`, `g15c_shared_ro`,
      `lower_root`, and `g7_agx_shared_job_check_disjoint()` before mapping;
      verify all mapped leaf PTEs and all unmapped guard pages around every span.
15. **FM-2D-15 — Non-snooping ARM64 cache coherency corruption (`dc cvac` / `dc ivac`)**:
    - Apple M3 Max G15C is non-snooping with respect to CPU caches.
    - Missing `dc cvac + dsb sy` after uploading guest pixels into the cached
      64 MiB pool causes GPU to read stale DRAM zeros/old frames.
    - Missing `dc ivac + dsb sy` before CPU readback after GPU writes causes
      CPU to read stale cached data.
    - Leaving dirty CPU cache lines from initialization or partial writes in a
      GPU-written slot risks silent cache-line writeback clobbering GPU output.
    - *Mitigation*: Align every pool allocation to 16 KiB (multiple of 64 B
      cache line, preventing cross-slot false sharing); clean+invalidate entire
      pool/scratch on open; execute `dc cvac + dsb sy` after every CPU upload
      before GPU kick; execute `dc ivac + dsb sy` strictly AFTER proven GPU
      retirement and BEFORE CPU readback; never write CPU cache lines into a
      surface slot while GPU owns it.
16. **FM-2D-16 — Surface pool fragmentation, exhaustion, or evicting an active batch surface**:
    - If a surface requires more than 64 MiB (impossible since max surface is
      16 MiB) or the pool is full of older cached surfaces, allocation fails
      unless LRU eviction reclaims space. Evicting a surface referenced by the
      CURRENT batch would corrupt in-flight ops.
    - *Mitigation*: Pin every surface referenced by the current batch before
      evicting; evict least-recently-used unpinned surfaces (flushing any
      `gpu_dirty` evicted surface back to guest RAM first!); reject the batch
      with `G7_2D_ERR_POOL_FULL` if the current batch's working set exceeds
      64 MiB.
17. **FM-2D-17 — `src == dst` self-aliasing data race**:
    - Parallel 8x8 workgroups reading and writing the same surface (overlapping
      scroll blit, mirrored blit, stretched blit, self-quad, or in-place blur)
      produce torn pixels if executed in place.
    - *Mitigation*: Detect `src_surf_id == dst_surf_id` for every source-reading
      op (`BLT`, `BLUR8`, `QUAD2D` with `TEX`/`TEX_MUL`), verify source fits in
      the 16 MiB scratch slot, emit a 1:1 staging `BLT` into `G7_2D_SCRATCH_VA`
      followed by a `0x600215fe` strong-wide barrier, and retarget the real op
      to read from `G7_2D_SCRATCH_VA`.
18. **FM-2D-18 — Stale `cpu_dirty` / `gpu_dirty` coherency tracking**:
    - Skipping upload when CPU modified a surface drops guest writes; skipping
      readback on `SYNC_TO_CPU` or `SYNC_AFTER` leaves stale guest memory;
      uploading over a `gpu_dirty` surface without explicit `cpu_dirty` destroys
      prior GPU rendering.
    - *Mitigation*: Maintain explicit `cpu_dirty` and `gpu_dirty` flags per
      resident surface. On `cpu_dirty` (or first residency), upload from guest
      backing and clear `cpu_dirty`. When an op writes a surface, set
      `gpu_dirty = 1`. On `SYNC_TO_CPU`, `SYNC_FLUSH_ALL`, `SYNC_AFTER`, or
      LRU eviction of a `gpu_dirty` surface, read back to guest backing and
      clear `gpu_dirty`.
19. **FM-2D-19 — Double open, open after close/fault, or use when `VM_present` is closed/faulted**:
    - *Mitigation*: Reject with `G7_2D_ERR_STATE` / `G7_2D_ERR_FAULT`; any
      hardware/TTBAT/retirement fault latches terminally across `g7_2d_submit`,
      `g7_agx_shared_job` (when shared), and `g7_present_submit` (when standalone).
20. **FM-2D-20 — Guest backing copy callback failure**:
    - If guest GPA/PFN translation fails during upload or readback (e.g., bad
      PFN outside guest RAM), continuing would upload garbage or lose pixels.
    - *Mitigation*: Propagate callback failure immediately; fail the batch
      before GPU kick on upload failure, or return `G7_2D_ERR_GUEST_MEM` on
      readback failure.

---

## 4. Multi-Op HAL200 CDM Stream, IOTO Patching & Hazard Barrier Failures

21. **FM-2D-21 — Missing `0x600215fe` strong-wide barrier between dependent ops**:
    - On G15C, consecutive CDM launches without a barrier execute concurrently
      across clusters. Read-after-write (RAW), write-after-write (WAW), or
      write-after-read (WAR) hazards on the same surface (or `G7_2D_SCRATCH_VA`)
      corrupt output.
    - *Mitigation*: Track the set of surfaces read and written since the last
      barrier; emit `0x600215fe` whenever an incoming dispatch reads a recently
      written surface, writes a recently read/written surface, or uses scratch
      after scratch was written. Always emit `0x600215fe` after the final
      dispatch before `0x40000000` terminate.
22. **FM-2D-22 — Wrong HAL200 CDM word0 1D mask or pipeline pointer bitfields**:
    - On G15C HAL200, `word0` must clear bits 17..19 (`& 0xfff1ffff`) whenever
      `global_y < 2 && global_z < 2`; `word1` carries `ioto_va[47:38] << 22`,
      `word2` carries `ioto_va >> 6`, and `word3` carries `0x40000000 |
      ioto_va[47:40]`. Wrong bitfields fetch garbage IOTO programs.
    - *Mitigation*: Compute words 0..3 using the exact `agx3_compute_program_core.c`
      formula and verify every emitted launch record with an offline HAL200 CDM
      decoder in E2E tests.
23. **FM-2D-23 — CDM stream or dispatch slot overflow**:
    - Staging expansions can turn 256 batch ops into up to 512 GPU dispatches.
    - *Mitigation*: Size descriptor & IOTO arenas for 512 dispatches (256 KiB
      desc + 128 KiB IOTO) and CDM arena for 64 KiB (`512 * 44 + 4 = 22,532 B
      <= 64 KiB`); check remaining capacity before every dispatch append.
24. **FM-2D-24 — Re-entrant submit, TTBAT drift, or unproven retirement on `VM_present`**:
    - Submitting while `shared->busy`, while `inflight_count != 0`, or after
      external TTBAT corruption causes GMMU faults.
    - *Mitigation*: Acquire `g7_agx_shared_job` for `G7_AGX_SHARED_ROLE_PRESENT`
      (or verify idle + TTBAT in standalone mode), validate via
      `agxw_g15_job_check_compute_vm()`, verify physical readback of CDM stream
      head/tail, poll with bounded timeout + poll backstop, verify exact tag,
      generation, retired count, and `agxw_g15_job_retirement_proven()`, and
      always release on non-terminal error.
25. **FM-2D-25 — Unflushed desc/IOTO/CDM writes before doorbell**:
    - *Mitigation*: Clean PoC on touched desc, IOTO, and CDM byte spans plus
      `agxw_boot_barrier()` before `agxw_g15_job_check_compute_vm()` and
      `agxw_g15_job_submit_compute()`.
26. **FM-2D-26 — Generation counter wraparound**:
    - *Mitigation*: Enforce `G7_2D_MAX_GENERATION = 0xfffffeffu` matching
      `g7_present_submit.c`.

---

## 5. Pixel Math & D3D9 / Aero Glass Semantic Drift Failures

27. **FM-2D-27 — `StretchRect` bilinear half-texel shift or rounding drift**:
    - Using `x * sw / dw` or float division instead of `((idx + 0.5) * sw / dw)
      - 0.5` with 8.8 weight rounding and `+32768 >> 16` fails `D3DCHECK stretch`
      (2x2 -> 128x128 exact 16,384/16,384 match).
    - *Mitigation*: Use exact integer rational axis math (`num = (2*idx + 1)*sw
      - dw`, `den = 2*dw`, `w = (rem*256 + dw) / den`) and exact `+32768 >> 16`
      channel blending identically in GLSL and Metal.
28. **FM-2D-28 — `X8R8G8B8` undefined alpha leaking into `A8R8G8B8` or blend**:
    - *Mitigation*: Force alpha `0xFF` on source reads when `src_is_xrgb` is
      set, on BLT output when `src_is_xrgb || dst_is_xrgb || force_opaque`, and
      on destination writes when `dst_is_xrgb` is set (including early-return
      `src == 0` / `sa == 0` blend paths, matching `umd_write_pixel_fast_blend_argb`).
29. **FM-2D-29 — Triangle diagonal seam gap or double-draw under D3D9 top-left rule**:
    - Evaluating shared edges `(A -> B)` and `(B -> A)` in opposite vertex
      orders can differ by 1 ULP in float32, leaving a 1-pixel gap or double-
      blended seam along shared diagonals.
    - *Mitigation*: Canonicalize edge endpoints lexicographically `(lo, hi)` so
      `e(B, A) == -e(A, B)` bit-for-bit, and evaluate D3D9 pixel centers at
      integer `(px, py)` with exact `tl(a, b) = (b.y < a.y) || (b.y == a.y &&
      b.x > a.x)`.
30. **FM-2D-30 — Texture bilinear rounding (`u * tw - 0.5`) or wrap/clamp edge mismatch**:
    - *Mitigation*: Match `umd_sample_2d_fast_argb` verbatim: wrap `[0, 1)` with
      `u == 1.0 -> 0.0`, `fx = u * float(tw) - 0.5`, `ix = uint(wx * 256.0 + 0.5)`,
      and 2-stage packed `umd_bilinear_argb` (`+0x00800080 >> 8`).
31. **FM-2D-31 — Alpha blend `div255` off-by-one or overflow saturation bug**:
    - Approximating `/ 255` with `>> 8` produces visible dark banding on Aero
      Glass layers; failing to saturate premultiplied `src + dst*(1-a)` wraps
      highlights to black.
    - *Mitigation*: Implement exact `umd_div255_2x8` (`((x + 0x800080 + ((x +
      0x800080) >> 8)) >> 8)`) and saturating `umd_add_sat_2x8` in both GLSL
      and Metal.
32. **FM-2D-32 — 8-tap blur weight/add clamping or NaN propagation**:
    - Unclamped HDR sums wrap 8-bit channels; NaN coordinates poison output.
    - *Mitigation*: Clamp accumulated RGBA to `[0.0, 1.0]` before `* 255.0 +
      0.5` conversion; reject non-finite inputs at batch admission.

---

## 6. Host Metal Backend (`g7_2d.metal` + `accel2d.inc`) Parity & Fault Failures

33. **FM-2D-33 — Shader compilation or missing pipeline entry point silently ignored**:
    - *Mitigation*: Fail closed on missing `g7_2d.metal` or any missing entry
      point (`g7_2d_blt`, `g7_2d_quad`, `g7_2d_blur8`) before advertising
      `G7_2D_STATUS_IDLE`.
34. **FM-2D-34 — Missing hazard barrier between dependent dispatches in a Metal command buffer**:
    - Metal compute encoders allow concurrent dispatch execution unless
      `[enc memoryBarrierWithScope:MTLBarrierScopeBuffers]` (or separate
      encoders) separates dependent ops.
    - *Mitigation*: Emit `[enc memoryBarrierWithScope:MTLBarrierScopeBuffers]`
      under the exact same RAW/WAW/WAR hazard tracker as `g7_2d_submit.c`, wait
      for `[cmd waitUntilCompleted]`, and check `cmd.status ==
      MTLCommandBufferStatusCompleted`.
35. **FM-2D-35 — Divergent validation or pixel math between Metal and G15C**:
    - *Mitigation*: Share the exact `accel2d_abi.h` structs, constants, and
      validation rules; mirror every pixel math helper 1:1 between
      `g7_2d_*.comp` and `g7_2d.metal`; prove exact match against CPU reference
      in a real macOS Metal GPU E2E harness.
36. **FM-2D-36 — Buffer offset overflow or Metal 256-byte alignment error**:
    - *Mitigation*: Align pool slots to 16 KiB (`G7_2D_POOL_ALIGN`), validate
      `offset + bytes <= buffer.length` before every dispatch, and pass uniform
      descriptors via `[enc setBytes:...]`.
37. **FM-2D-37 — ObjC autorelease leak across thousands of DWM frames**:
    - *Mitigation*: Wrap every Metal submit/sync entry point in `@autoreleasepool`.

---

## 7. Freestanding ARM64 Codegen, Combined Mode Isolation & Qualification Boundary

38. **FM-2D-38 — Floating-point or CRT symbol leakage in freestanding ARM64 UEFI build**:
    - Any `float`/`double` expression in `g7_2d_submit.c` pulls in `_fltused`;
      large stack arrays pull in `__chkstk`; unaligned 128-bit stores emit
      `stur qN`.
    - *Mitigation*: Keep `g7_2d_submit.c` 100% integer-only with all large
      state/scratch in static `.bss`, use aligned GPR bursts for DMA writes,
      and verify with `clang --target=aarch64-windows-msvc -O2 -ffreestanding
      -mstrict-align` + `llvm-nm` + `llvm-objdump` audit (zero `_fltused`,
      zero `__chkstk`, zero `stur qN`).
39. **FM-2D-39 — Regression of `g7_present_submit` or `e2e_combined_host`**:
    - Adding minimal read-only VM handle accessors to `g7_present_submit.{h,c}`
      must not disturb existing present behavior, UAT counts, or dual-VM
      `e2e_combined_host.c` verification.
    - *Mitigation*: Keep `g7_present_submit.{h,c}` changes minimal and strictly
      additive, and re-run `e2e_combined_host` to 100% pass.
40. **FM-2D-40 — Qualification boundary**:
    - Wave 1 offline E2E verifies: (a) real Mesa AGX3B compilation + `AGX3b.xml`
      disassembly audit + byte-identical rebuilds, (b) freestanding ARM64 COFF
      cross-compile + symbol/codegen audit, (c) `g7_2d_submit.c` + `e2e_combined_host.c`
      host E2E with real 42/42 UAT + HAL200 CDM + IOTO relocation verification
      (`executed_on_device: false` for G15C RTKit silicon), and (d) real macOS
      Apple Silicon Metal GPU execution of `g7_2d.metal` + `accel2d.inc` across
      all BLT/QUAD2D/BLUR8/fault cases. Live J516c UEFI silicon execution and
      WDDM/AuroraCsm integration are Wave 2/3.
