# Combined G15C Desktop Presentation + Native Triangle Failure Model (`firmware/agx`)

Documented before implementing or testing concurrent G15C desktop compute
presentation (`firmware/agx/present/`) and native G15C triangle rendering
(`firmware/agx/render/`) on a single J516c (`T6031` / `Mac15,9` / `M3 Max` /
`AGX_CHIP_G15C` / `26B123` & `26C60`) firmware session, per `AGENTS.md`.

Every failure mode below must fail closed before writing GPU MMIO, before
switching hardware `TTBAT[ctx]`, before ringing a doorbell, or before
advertising readiness or a pass.

## Architecture Summary

Upstream `agxw_g15_job.c` enforces a single open `struct agxw_g17_job` per
`struct agxw_g17_boot` (`boot->job_contexts != 0u` returns
`AGXW_G17_JOB_ERR_BUSY`), and that single job installs both graphics queues
(`q_ta`, `q_fs`, render UMA slot 33, PB manager 0) and the compute queue
(`q_cp`, compute UMA slot 1). Meanwhile, the pinned desktop compute bundle
(`g7_present_bundle.h`) and pinned triangle render bundle (`g7_render_bundle.h`)
both use fixed user GPU VAs that collide at `0x40_0000_0000`, `0x60_0000_0000`,
and `0x100_0010_0000`.

The opt-in RAM-only combined profile (`G7_AGX_MODE == 6`, selected by passing
both `--agx-present` and `--agx-triangle` with `--trial-console
--adaptive-cooling --wddm-irq --trial-timing`) resolves both constraints by
running **one** shared `struct agxw_g17_job` on a single claimed context slot
(`ctx` in `[5..62]`) with **two strictly isolated 42/42 user UAT VMs**:

- `VM_present` (`ttb0_p`, `ttb1_p`): maps only present's 6 spans (3,076 pages +
  13 unmapped guards) plus the 464 `agxw_g15_job` driver objects.
- `VM_render` (`ttb0_r`, `ttb1_r`): maps only render's 5 spans (266 pages + 11
  unmapped guards) plus the same 464 `agxw_g15_job` driver objects aliased once
  during open via `agxw_g15_job_rebind_ex(..., flags=0)`.

Transitions between `VM_present` and `VM_render` are strictly synchronous and
BSP-only, gated on `agxw_g15_job_handoff_ready()`, outgoing TTBAT readback,
`agxw_g15_job_handoff_fast()`, `agxw_g15_boot_replace_context()` (Peterson
handoff lock + PoC clean + barrier + `tlbi aside1os`), and incoming TTBAT
readback.

## 1. Profile, Composition & Pairing Safety Failures

1. **FM-C01 — Non-RAM or persistent profile admission**:
   - Enabling combined mode alongside `--live-status`, `--live-control`,
     `--fast-display`, or without `--trial-console`, `--adaptive-cooling`,
     `--wddm-irq`, `--trial-timing`, or `--trial-capture` (when pairing) risks
     exposing an experimental combined GPU path to persistent guest storage.
   - *Mitigation*: Fail closed in `firmware/nvme/profiles.py`,
     `firmware/nvme/pair.py`, `firmware/agx/present/desktop.py`, and Aura
     `hv_g7_agx.inc`.
2. **FM-C02 — Mismatched checkouts or unpinned/tampered shader bundles**:
   - Passing different `GLASS` checkouts, passing the same directory for both
     shader bundles, or supplying an unpinned/modified `g7_present_bundle.h` or
     `g7_render_bundle.h` can link incompatible ISA/VA tables.
   - *Mitigation*: Refuse distinct `GLASS` paths or identical shader paths in
     `profiles.py`; verify both pinned SHA-256 digests and receipts in
     `desktop.py::compose_desktop()`.
3. **FM-C03 — Regression of existing standalone profiles or guest isolation**:
   - Combined mode must not alter Modes 1–3 (`boot-only`, `render`, `depth`),
     Mode 4 (`--agx-present` RAM or `--live-status`), or Mode 5
     (`--agx-triangle` RAM with CPU scanout), nor expose guest GPU caps
     (`GXP_BUILD_CAPS` stays `0x3u`, `GxpAgxCapabilityLive` returns `FALSE`),
     nor weaken cooling/upload/Stage-1 MMIO guard checks.
   - *Mitigation*: Keep standalone open paths (`shared == NULL`) intact; enforce
     all host safety audits in `desktop.py` and re-verify existing E2E suites.
4. **FM-C04 — Non-reproducible build or pairing replay mismatch**:
   - `pair.py` replays `prepare.py` via `profiles.flags()` and byte-compares
     every composed overlay file including `G7Agx.lib`.
   - *Mitigation*: Preserve exact CLI round-tripping in `profiles.flags()` and
     verify bit-identical repeat composition + pairing replay in offline E2E.

## 2. Overlapping GPU Memory & Physical DMA Isolation Failures

5. **FM-C05 — Physical DRAM or CPU VA aliasing across engines or carveouts**:
   - If any present buffer, render buffer, or UAT root overlaps another span,
     `lower_root`, or any of the 7 iBoot carveouts, one engine's DMA corrupts
     the other engine or firmware state.
   - *Mitigation*: Register every present and render physical/CPU span and UAT
     root in `g7_agx_shared_job` and fail closed on any pairwise overlap before
     UAT mapping or TTBAT publication.
6. **FM-C06 — Driver-object aliasing clobbering user PTEs or guard pages**:
   - Mapping the 464 `agxw_g15_job` driver objects into `VM_render` via
     `agxw_g15_job_rebind_ex(..., allow_aliased=0)` could fail or collide with
     user spans or unmapped guard pages (`0x100000000` and span boundaries).
   - *Mitigation*: Pass `flags=0` (`allow_aliased=0`) to `rebind_ex`; verify
     every user leaf PTE (3,076 present / 266 render) and every unmapped guard
     page (13 present / 11 render) both BEFORE and AFTER open/rebind.
7. **FM-C07 — Stale ASID TLB across overlapping VAs (`0x40_0000_0000`, `0x60_0000_0000`, `0x100_0010_0000`)**:
   - Missing `tlbi_asid` or failed `TTBAT[ctx]` replacement could route
     compute writes at `0x60_0000_0000` into render's `color_pa` (or vice versa)
     or read stale parameters at `0x40_0000_0000`.
   - *Mitigation*: Require non-NULL `boot->ops.tlbi_asid`, always switch via
     `agxw_g15_boot_replace_context()` (Peterson handoff lock + PoC clean +
     barrier + `tlbi aside1os`), verify post-write `TTBAT[ctx]` readback, and
     run a full startup round-trip self-test (`Compute Pass 1 -> Render Pass 1
     & 2 -> Inverted Compute Pass 2`) followed by verifying that render's
     128x128 `color_pa` pixels remained untouched after Compute Pass 2.
8. **FM-C08 — DMA pool, readback tail, host tail, or UAT table exhaustion**:
   - Combined mode allocates both VMs' page tables and private client buffers
     alongside the single ~1.45 GiB `agxw_g15_job` pool.
   - *Mitigation*: Keep one shared `agxw_g15_job` (~1.45 GiB), allocate
     present's 36 MiB destination from `READBACK_BYTES` (cached tail) and
     render's 4.16 MiB + present's 12.06 MiB from `RETAIN_BYTES` (~75 MiB
     headroom inside the existing 1632 MiB reserved pool), and verify UAT table
     count stays well within `pool.tables[1024]`.

## 3. Single Firmware Job Context & Ordering Failures

9. **FM-C09 — Double job open or duplicate role attachment**:
   - Opening a second `agxw_g17_job` or attaching `present` or `render` twice
     must fail closed with `BUSY` / `STATE` before mutating allocations or UAT.
10. **FM-C10 — Re-entrant submit or VM switch while GPU work is in flight**:
    - Switching `TTBAT[ctx]` while TA, FS, or CP still has in-flight work or
      unproven retirement causes immediate GMMU faults or silent DMA corruption.
    - *Mitigation*: Enforce `shared->busy` mutual exclusion AND
      `agxw_g15_job_handoff_ready(&shared->job)` (all rings drained, TA/FS/CP
      stamps at target, render/compute UMA completed == submitted, all 3
      channels idle) before every acquire and before every VM switch.
11. **FM-C11 — TTBAT drift between submits or while idle**:
    - External corruption of `TTBAT[ctx]` before a submit or during idle
      polling must trigger an immediate terminal fault rather than ringing a
      doorbell under the wrong address space.
    - *Mitigation*: Verify `agxw_g17_boot_read_context()` matches the expected
      active VM on every acquire, after every `replace_context()`, and inside
      `g7_agx_shared_job_idle()`.
12. **FM-C12 — Split-brain on failed `rebind_ex` / `handoff_fast` / `replace_context`**:
    - If `agxw_g15_job_handoff_fast()` updates `job->vm_ttb` and
      `agxw_g15_boot_replace_context()` subsequently fails (or TTBAT readback
      disagrees), `job->vm_ttb` and hardware `TTBAT[ctx]` diverge.
    - *Mitigation*: Treat any failure during `rebind_ex`, `handoff_fast`,
      `replace_context`, or TTBAT readback verification as a terminal shared
      fault (`agxw_g15_job_fail_stop()` + `shared->faulted = 1`).
13. **FM-C13 — Tag/generation mismatch, unexpected IDLE, or generation ceiling**:
    - Interleaved render and compute submissions maintain independent
      `job->generation` (render) and `job->compute_generation` (compute)
      counters on the shared `agxw_g17_job`.
    - *Mitigation*: Verify exact `retired_tag`, exact expected per-engine
      generation/retired count, `inflight_generation == 0`,
      `inflight_count == 0`, per-engine generation retirement proof, global
      `agxw_g15_job_retirement_proven()`, and `G7P_MAX_GENERATION` /
      `G7R_MAX_GENERATION` ceilings.
14. **FM-C14 — AP access or lock-held polling**:
    - APs run with DRAM-only TTBR0 and only touch the VGA BAR2 mailbox under
      `CsmDevLock`; the BSP alone executes `G7PresentFrame`,
      `G7TriangleService` (after releasing `CsmDevLock`), `G7PresentService`,
      and `G7PresentAbort`.

## 4. Fault Handling, Partial Admission & Powerdown Failures

15. **FM-C15 — Partial startup admission**:
    - If compute preflight passes but render attach, 2-pass render preflight,
      round-trip compute pass 2, or cross-buffer isolation verification fails,
      neither `desktop-ready` nor `triangle-ready` may be advertised,
      `G7TriangleState` must remain `0` (disabled), `G7PresentHost` must remain
      `NULL`, and `g7_agx_stop()` must power off the GPU before Windows starts.
16. **FM-C16 — Asymmetric fault containment**:
    - Because both paths share one `agxw_g17_job` and one `agxw_g17_boot`, any
      hardware/firmware/TTBAT/verification fault in either engine must latch
      `shared->faulted = 1`, fail-stop `shared->job`, block all future calls
      from BOTH engines, set `G7TriangleState = G7_TRI_FAULT` under
      `CsmDevLock`, reset `G7PresentHost` + CPU display shadow (`LastFrameValid
      = FALSE`, `LastPresentW/H = 0`) for clean CPU scanout fallback, and power
      down the GPU cleanly via `g7_agx_stop()`.
17. **FM-C17 — Bad caller inputs leaking `busy` or mutating state**:
    - Invalid `g7_present` bounds/source aliasing or invalid `g7_render_frame`
      inputs must be rejected BEFORE mutating `TTBAT[ctx]` or leaving
      `shared->busy = 1`. Every non-terminal error path after `acquire()` must
      call `release()`.
18. **FM-C18 — Unclean powerdown, wedged close, or premature fan release**:
    - `g7_agx_stop()` must be idempotent, clear `triangle_out = NULL`, close
      both `g7_present_close()` and `g7_render_submit_close()`, call
      `g7_agx_shared_job_close()` (failing-stop if anything is wedged or
      unproven), retain all DMA/UAT pages until host reboot, and power off the
      GPU (`agxw_g15_boot_gpu_off()`) before `ReleaseLegacyPowerSession`
      releases the fan/power session.
19. **FM-C19 — Freestanding ARM64 codegen / link hazards**:
    - Zero floating-point types/instructions, zero `_fltused`, zero `__chkstk`,
      zero `stur qN`, zero duplicate symbols, bounded stack frames, and exact
      dual-order linking with Mu `CompilerIntrinsicsLib`.
20. **FM-C20 — Qualification boundary / false success**:
    - Offline host E2E (real 42/42 UAT + upstream `agxw_g15_job.c` + 5 Mesa
      AGX3B render validators + HAL200 CDM compute decoder + fault injection +
      ARM64 COFF/EDK2/EFI link audits + pairing replay) verifies logic, memory
      isolation, handoff ordering, and packaging (`executed_on_device: false`).
      It does NOT prove live J516c silicon timing, real RTKit Peterson handoff
      lock latency, or Windows guest scanout; those require an actual
      disposable J516c RAM boot.
