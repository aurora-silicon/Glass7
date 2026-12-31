# Native G15C Fixed-Triangle Render Path Failure Model (`firmware/agx/render`)

Documented before modifying or extending `firmware/agx/render/` per `AGENTS.md`.
Every failure class below must fail closed before writing GPU MMIO, before
ringing a doorbell, or before advertising a pass.

## 1. Shader Compilation, ISA Encoding & Determinism Failures

1. **Wrong chip or ISA encoding**:
   - Compiling for AGX2, AGX3C (M5), or AGX3D (G18G) instead of `AGX_CHIP_G15C`
     + `AGX_ISA_ENCODING_AGX3B` faults the J516c USC immediately.
   - *Mitigation*: Pin `AGX_CHIP_G15C` / `AGX_ISA_ENCODING_AGX3B`, disassemble
     all 4 binaries (VS, FS, BG Clear, EOT Store) through `AGX3b.xml` up to exact
     `0x0000000e` (`stop`), and require all trailing padding bytes to be `0x00`.
2. **Wrong code-container constant program**:
   - Emitting the fragment constant program for VS (`fragment = true`) or the
     vertex/compute constant program for FS/BG/EOT (`fragment = false`) breaks
     USC helper linkage at entry `- 0x40`.
   - *Mitigation*: Verify the 64-byte constant program at `lead + 0x40` inside
     every packed container against `agx3_build_container_constant_program()`
     for the exact stage type (`fragment = false` for VS, `true` for FS/BG/EOT).
3. **Unexpected preamble, scratch, texture, sampler-heap, ray-traversal, or zero-page redirect**:
   - Any shader stage requesting a preamble, scratch spill, `spectpr` scratch,
     threadgroup memory, `txf`, sampler heap, resource-info query, ray
     traversal, or speculative load from unmapped `AGX_ZERO_PAGE_ADDRESS`
     (`0x100000000`) violates the fixed freestanding VM layout.
   - *Mitigation*: Fail closed inside `g7_render_compiler` on any disallowed
     `agx_shader_part_info` flag and verify `0x100000000` remains an unmapped
     guard page in the UAT VM.
4. **Non-deterministic bundle or stale receipt**:
   - If compiler sources (`g7_render_compiler.c`, `g7_render.h`) or GLSL sources
     change without regenerating `g7_render_bundle.h`, or if repeat builds
     diverge, paired builds cannot authenticate the shader bundle.
   - *Mitigation*: Record `isa_encoding`, `mesa_commit`, `glass7_commit`,
     `vs_source_sha256`, `fs_source_sha256`, `compiler_source_sha256`,
     `header_source_sha256`, and all output SHA-256 digests in
     `render_shaders.json`; prove bit-identical repeat compilation in E2E.

## 2. Freestanding ARM64 Codegen & Pure-Integer Encoding Failures

5. **Floating-point / SIMD / stack-probe emission in freestanding ARM64**:
   - Any `float`/`double` type or unaligned SIMD store (`stur qN`) causes
     `_fltused` link failures, `__chkstk` calls, or EL1 alignment faults in
     `AuroraCsm`.
   - *Mitigation*: Strictly zero floating-point types/instructions across all
     freestanding C headers and sources (`g7_render.h`, `g7_render_encode.c`,
     `g7_depth.{h,c}`, `g7_depth_probe.{h,c}`, `g7_render_submit.{h,c}`,
     `g7_render_trial.{h,c}`). Audit all ARM64 COFF objects for zero `_fltused`,
     zero `__chkstk`, zero `stur qN`, and bounded stack frames.
6. **Inaccurate integer-to-f32 color or pixel-to-NDC conversion**:
   - Rounding errors in `u8 / 255.0f` or `(2 * coord_px) / dim_px - 1.0f` shift
     UNORM8 output by +/-1 LSB or move triangle edges onto pixel centers.
   - *Mitigation*: Implement exact round-to-nearest-even 64-bit integer IEEE-754
     binary32 encoders (`g7r_u8_unorm_to_f32_bits`, `g7r_px_to_ndc_f32_bits`,
     `g7r_argb8888_to_rgba_f32_bits`) and verify all 256 UNORM8 values
     exhaustively plus pixel-to-NDC coordinates in E2E.
7. **Silent ignoring of malformed draw/frame state**:
   - Non-zero `viewport_x`/`viewport_y` with zero `viewport_w`/`viewport_h`,
     out-of-range booleans (`> 1`), `depth.load_enable`/`store_enable` when
     `depth.enable == 0`, or NaN/Inf `clear_rgba_bits` or vertex coordinates
     could silently encode corrupt PPP/VDM/ZLS state.
   - *Mitigation*: Fail closed in `g7_render_encode_frame()` before touching
     VDM or DATA buffers.

## 3. Single-Context Ownership, UAT Isolation & Non-Snooping Coherency Failures

8. **Co-residency collision on J516c single `agxw_g17_job` (`boot->job_contexts != 0`)**:
   - Upstream `agxw_g15_job.c` strictly permits one open `agxw_g17_job` per
     `agxw_g17_boot` (`if (boot->job_contexts != 0u) return AGXW_G17_JOB_ERR_BUSY`).
     Furthermore, `g7_present_submit.c` privately owns `g_psub.job`, faults on
     TTBAT drift, and maps `0x40_0000_0000`, `0x60_0000_0000`, and
     `0x100_0010_0000` (all overlapping `g7_render`'s fixed VAs).
   - *Mitigation*: `g7_render_submit_open()` / `g7_render_submit_init()` fail
     closed with `G7R_SUBMIT_ERR_BUSY` whenever `boot->job_contexts != 0u`.
     For a first J516c disposable hardware trial, run render as the sole owner
     of the G15C job session while Windows scanout stays on the CPU presenter
     (matching `drivers/graphics/wddm/UMD_MINIPORT_INTERFACE.md` section 3).
9. **Missing guard pages or post-open UAT clobber**:
   - Leaving `0x100000000` (`AGX_ZERO_PAGE_ADDRESS`) or pages adjacent to
     VDM, DATA, COLOR, USC_HELPER, USC_CODE, or DEPTH mapped allows silent
     out-of-bounds GPU DMA instead of immediate deterministic GMMU faults.
   - *Mitigation*: Verify all 11 guard pages (13 in depth mode) AND every leaf
     PTE (266 render / 526 depth) both BEFORE TTBAT publication AND AFTER
     `agxw_g15_job_open()`.
10. **Non-snooping T6031 DRAM visibility and cached readback coherency**:
    - T6031 UAT and GPU engines do not snoop CPU caches. Writing shader code,
      VDM, PBE, or uniforms without PoC cleaning leaves stale RAM; conversely,
      cleaning a cached destination buffer over GPU output or reading cached
      output without `dc ivac` invalidation corrupts or returns stale pixels.
    - *Mitigation*: Require non-NULL `clean_poc`; verify physical DRAM readback
      (strictly `<= 48 B` within one 16 KiB page, matching `g7_agx_platform.c`'s
      `physical_read` contract) of `usc_helper`, `usc_code`, and `vs_uniform`
      after open, and of VDM head, VDM terminate word, and Gen9 PBE descriptor
      before every submit. Clean all buffers once at open, clean only CPU-written
      VDM + DATA per submit, and when `G7R_OPEN_CACHED_COLOR` is enabled,
      invalidate (`dc ivac` + `dsb sy`) the rendered color rows strictly after
      proven retirement.

## 4. Live-Trial Timing, Fault Latching, Lifecycle & Readback Verification Failures

11. **Thermal watchdog starvation or WDDM TDR breach during wait**:
    - Blocking for 10 seconds (`G7R_SUBMIT_TIMEOUT_US`) in a live 16-CPU
      disposable J516c session stalls Aura's ~1.05 s SMC cooling loop and
      exceeds WDDM's 2 s TDR budget.
    - *Mitigation*: `G7R_OPEN_LIVE_TRIAL` enforces a `2.0 s` startup deadline
      (`45,000` poll backstop) for the first frame and a `500 ms` steady-state
      deadline (`12,000` poll backstop) for subsequent frames, using `10 us`
      polls for the first `200` iterations (2 ms) then `50 us` steps. Legacy
      `g7_render_submit_init()` callers (Mode 5 `--agx-triangle`) automatically
      switch from the `10 s` preflight budget to the `500 ms` steady-state
      budget once post-preflight draws begin (`retirements >= 2` in non-depth
      mode), staying strictly below both the 1.0 s Windows escape timeout and
      Aura's ~1.05 s cooling loop.
12. **Stale completion, unexpected IDLE, TTBAT drift, or generation exhaustion**:
    - Returning success on `AGXW_G17_JOB_SERVICE_IDLE` while work is in flight,
      mismatched `retired_tag`, unproven retirement, TTBAT drift, or exceeding
      `agxw_g15_job.c`'s `0xffffff00u` draw ordinal ceiling risks silent buffer
      reuse while GPU DMA is still active.
    - *Mitigation*: Fail closed via unified `terminal_fault()` (capturing
      GMMU/diag snapshot, calling `agxw_g15_job_fail_stop()`, latching
      `faulted = 1`, and returning `NULL` readback pointer). Enforce
      `G7R_MAX_GENERATION = 0xfffffeffu`.
13. **Double open, post-close submit, or in-flight close**:
    - Re-opening an already attempted session or submitting after close can
      corrupt retained firmware objects; closing while work is still in flight
      can let parent `g7_agx_stop()` power down a busy engine.
    - *Mitigation*: `g7_render_submit_open()` is strictly single-shot per
      firmware session; `g7_render_submit_close()` verifies zero in-flight work
      (calling `agxw_g15_job_fail_stop()` if wedged), marks `closed = 1`,
      blocks all subsequent submits, retains firmware DMA/UAT mappings, and
      leaves GPU power-off strictly to parent `g7_agx_stop()`.
14. **Silent pass on stuck, zeroed, single-pass, or corrupted pixel readback**:
    - A single draw or spot-check can miss wrong clear color, R/B channel swap,
      bounding-box fill instead of triangle rasterization, or aliased destination
      corruption.
    - *Mitigation*: Gate live admission on the 2-pass inverted 128x128
      qualification self-test (`32,768` pixels verified). For every trial
      request, require nonzero `request_id`, reject destination buffers aliasing
      private GPU DMA, verify pixels with exact 64-bit integer edge-function
      math (`wrong_pixels == 0`), and emit correlated `request_id`, `generation`,
      `tag`, GPU timestamps, and full-surface 64-bit FNV-1a digest.
15. **Unqualified or stale hardware trial receipt**:
    - A boot that aborts before Windows starts or fails GPU shutdown can leave
      an old 128 KiB `G7RAM1` receipt on disk, or a log with CPU fallback /
      fault markers could be misread as a GPU pass.
    - *Mitigation*: `verify_trial_receipt.py` requires a fresh `G7RAM1` receipt
      distinct from `--previous`, exact startup self-test pass markers,
      monotonic correlated `[G7RTRIAL]` records with `wrong=0`, zero fault/abort
      markers, all 15 APs parked, `[G7AGX] power-off 0`, and
      `[CSM-POWER] close ack=1`.

## 5. Qualification Boundary

Offline compilation, ARM64 COFF/EFI closed-link audits, Mesa AGX3B stream
validators, upstream `agxw_g15_job` in-memory firmware-responder E2E, and
synthetic receipt verifier tests establish compiler correctness, packet/UAT
conformance, and fail-closed state-machine behavior (`executed_on_device: false`).
They do **not** prove live J516c silicon execution, real RTKit timing, or guest
Windows display scanout; those require an actual disposable J516c RAM trial.
