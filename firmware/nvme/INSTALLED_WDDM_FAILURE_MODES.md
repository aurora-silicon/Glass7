# Installed NVMe WDDM 1.1 + Aero Glass + G15C Accel2D + NEON JIT Failure Model

Documented before writing any profile patches, Mu overlay glue, deployment
planner, or verification code (`installed-wddm-profiles.patch`,
`mu-installed-accel2d.patch`, `wddm_install_plan.py`, and
`verify_installed_wddm_plan.py`), per `AGENTS.md`.

Every failure mode below must fail closed before mutating the physical J516c
Arch ESP (`/dev/nvme0n1p6`), `/etc/glass7.sha256`, or the bound 32 GiB Glass7
NVMe COW partition (`/dev/nvme0n1p14`), and must guarantee an atomic,
1-command rollback to the verified XDDM 1728×1117 desktop.

---

## Target Promotion Architecture

Promote the `board70`-qualified stack (WDDM 1.1 `g7w11.sys` + `g7umd.dll`
`wddm-panel-ps20`, Aero Glass DWM, G15C `accel2d` BAR2 `+0x610..+0x63C`
compute offload, and 16-XMM ARM64 NEON SSE/SSE2/SSE3 JIT) to the standalone
installed J516c NVMe desktop profile:

```text
prepare.py / pair.py flags:
  --persistent --smp-jit --cpus 16 --trial-timing
  --live-status --live-control --adaptive-cooling
  --worker-wake --ide-only --wddm-irq --accel2d
  --agx-present <GLASS> <PRESENT_SHADERS>
```

Key architectural invariants:
- **`--agx-triangle` remains strictly RAM-only (`--trial-console`)**: Installed
  Aero Glass + DWM + WinSAT acceleration runs entirely on `VM_present`'s single
  compute queue (`q_cp`) via `G7Accel2d` (`G7_AGX_MODE == 4`, `G7_ACCEL2D=1`).
  Omitting `VM_render` (`G7_AGX_MODE == 6`) eliminates TTBAT context switches,
  keeps the AGX pool well within budget, and isolates experimental 3D triangle
  mailbox trials to RAM-only boots.
- **No guest GPU capability advertisement**: `GXP_BUILD_CAPS` stays `0x3u` and
  `GxpAgxCapabilityLive()` stays `FALSE`; GPU work executes strictly on BSP
  from validated descriptors with private non-recycling DMA buffers.
- **Arch Linux ARM stays permanent default**: `aura-try` remains one-shot,
  spent by Stage 1 before launching `Glass7/aura.bin`.

---

## 1. Memory Budget & Pool Exhaustion Failures (`<= 2048 MiB` Limit)

### FM-IW-01 — `g7_agx_reserve()` Pool Exceeds 1720 MiB Static Cap or 2048 MiB Host Cap
- **Failure**: `G7AgxHost.inc::g7_agx_reserve()` rejects any reservation
  `> 2048 MiB` (`2048ULL << 20`), non-16 KiB-aligned size, or `cached >= bytes`,
  and `g7_agx_platform.c` enforces `_Static_assert(RETAIN_BYTES + CACHED_BYTES <= (1720 << 20))`.
  If Mode 4 + `G7_ACCEL2D` exceeds either limit (or if someone combines
  additional large cached pools), `g7_agx_reserve()` returns `0` or compilation
  fails.
- **Exact Byte-Level Memory Budget Accounting (`G7_AGX_MODE == 4`, `G7_ACCEL2D=1`)**:
  - `G7P_READBACK_BYTES` (`4096 × 2304 × 4`): `37,748,736 B` (**36 MiB**, cached)
  - `RETAIN_BYTES` (`1600 MiB - 36 MiB`): `1,639,972,864 B` (**1,564 MiB**, Normal-NC DMA; holds RTKit FW/graph/UAT tables + `g7_present` 12 MiB + 64 KiB + `g7_2d` 576 KiB)
  - `ACCEL2D_POOL_BYTES` (`G7_2D_POOL_SIZE`): `67,108,864 B` (**64 MiB**, cached WB with explicit `dc cvac`/`dc ivac`)
  - `ACCEL2D_SCRATCH_BYTES` (`G7_2D_SCRATCH_SIZE`): `16,777,216 B` (**16 MiB**, cached WB)
  - `HOST_BYTES` (`AGXW_G17_JOB_MEM_HOST`): `33,554,432 B` (**32 MiB**, cached CPU-only)
  - `CACHED_BYTES` (`36 + 64 + 16 + 32`): `155,189,248 B` (**148 MiB**)
  - **Total `g7_agx_reserve()`**: `1,564 + 148` = **`1,712 MiB`** (`1,795,162,112 B`)
    - Margin under `1720 MiB` static assert: **+8 MiB**
    - Margin under `2048 MiB` `g7_agx_reserve()` cap: **+336 MiB**
    - Delta over already-verified installed `--agx-present` (`1632 MiB`): **+80 MiB**
- **Additional Fixed UEFI/EL2 Allocations (Outside `g7_agx_reserve`)**:
  - `G7PresentState.SnapBuf`: `12 MiB` (+ 12 KiB 16 KiB-alignment slack)
  - `Glass7Disk.inc` persistent clean read cache (`4096 × 64 KiB`): `256 MiB` (drops the `1 GiB` volatile dirty RAM pool used by non-persistent builds)
  - Static `.bss` (`gG7Accel2dDescSnap` 64 KiB + `g_2d` / `g_2d_pfn_store` ~1.2 MiB): `~1.3 MiB`
  - Aura EL2 COW map banks (`2 × 1024 × 4 KiB` + 64 KiB scratch): `8.0625 MiB` (bounded below `guest_phys_base` by `heapblock_set_limit`)
- **Mitigation**: Assert `agx_reserve_mib == 1712 <= 1720 <= 2048` in
  `desktop.py`, `wddm_install_plan.py`, and `verify_installed_wddm_plan.py`, and
  fail closed to CPU presentation if `AllocateAlignedReservedPages` ever fails.

### FM-IW-02 — Accidental Promotion of `--agx-triangle` (Mode 6) into Installed NVMe
- **Failure**: Allowing `--agx-triangle` alongside `--live-status` pulls in
  `VM_render`, `g7_agx_shared_job` TTBAT context switches, and `G7Triangle.inc`
  into persistent desktop boots, increasing fault surface and consuming extra
  DMA tables without accelerating DWM/Aero.
- **Mitigation**: `profiles.py` and `desktop.py` continue to forbid
  `--agx-triangle` with `--live-status` or `--live-control`, and
  `wddm_install_plan.py` rejects any `desktop.json` where `native_triangles` or
  `combined` is true.

---

## 2. Profile, Pairing & Mu Overlay Patch Composition Failures

### FM-IW-03 — `profiles.py` / `pair.py` / `prepare.py` Flag Skew
- **Failure**: Currently `profiles.py` rejects `--accel2d` whenever
  `--live-status` or `--live-control` is set, and `pair.py` rejects
  `--wddm-irq` unless `--trial-console --trial-capture` are both set. If
  `prepare.py` and `pair.py` diverge on allowed flags or patch ordering, `pair.py`
  will fail to match the Mu build tree or emit an unpaired `g7_payload.h`
  (missing `#define G7_AGX_PRESENT`, `G7_LIVE_STATUS`, or `G7_LIVE_CONTROL`).
- **Mitigation**: `installed-wddm-profiles.patch` updates `profiles.py`,
  `desktop.py`, `prepare.py`, and `pair.py` atomically so installed
  `--live-status [--live-control] --adaptive-cooling --wddm-irq --accel2d --agx-present`
  is identically validated and reproduced by both `prepare.py` and `pair.py`,
  while preserving every existing rejection (`--live-status` excludes
  `--trial-console`/`--trial-capture`/`--agx-triangle`/`--fast-display`;
  `--accel2d` requires `--wddm-irq --agx-present --adaptive-cooling`;
  `--live-control` requires `--live-status`).

### FM-IW-04 — Patch Hunk Conflicts Across `desktop.py`, `mu-agx-live.patch`, `mu-live-control.patch`, and `mu-installed-accel2d.patch`
- **Failure**: `desktop.py` edits `AuroraCsmUefiHost.c`, `AuroraCsmMachine.h`,
  `AuroraCsmDevices.c`, and `AuroraCsm.inf` in-place via exact anchor
  replacement; `prepare.py` then applies `mu-agx-live.patch`, optionally
  `mu-live-control.patch`, and `mu-installed-accel2d.patch`.
  - Applying `mu-live-control.patch` *before* `desktop.py` breaks
    `detect_profile()` (which expects `INERT_SERIAL_IN` and zero
    `Glass7Console.inc` for `"live-status"`).
  - Having `mu-installed-accel2d.patch` depend on lines added by
    `mu-live-control.patch` would break `--live-status --accel2d` builds
    without `--live-control`.
- **Mitigation**: Lock exact composition order in `prepare.py`:
  1. `mu-live-status.patch` (+ `mu-trial-timing`, `mu-thermal-trial`, `mu-ide-only`, `mu-worker-wake`)
  2. `compose_desktop(..., triangle=False, accel2d=True)`
  3. `mu-agx-live.patch`
  4. `mu-live-control.patch` (when `--live-control` is set)
  5. `mu-installed-accel2d.patch` (when `--live-status` and `--accel2d` are set,
     touching only context invariant across `--live-control` on/off).
  Verify both combinations (`--live-control` ON and OFF) end-to-end with zero
  fuzz and zero conflicts.

### FM-IW-05 — Trial/RAM Artifacts Leaking into Installed Firmware Pair
- **Failure**: Compiling `aura.bin` with `G7_RAM_ONLY`, `G7_TRIAL_CAPTURE`,
  `G7_TRIAL_CONSOLE`, `wintrial=`, or `G7PresentBench.inc` would either discard
  user writes silently or forcibly reboot mid-NTFS flush on a timer.
- **Mitigation**: `desktop.py` explicitly forbids `G7PresentBench` in
  `live-status`; `hv_g7_console.inc` compile-time `#error`s forbid mixing
  `G7_LIVE_STATUS` with `G7_TRIAL_CONSOLE`/`G7_TRIAL_CAPTURE`, and
  `hv_g7_present_allowed()` rejects `timed == true` for installed builds;
  `wddm_install_plan.py` checks binary markers (`G7BOOT1` / no `G7RAM1`, no
  `wintrial=`) on staged `aura.bin` when provided.

---

## 3. BSP Re-entrancy, Deadlock, Console Starvation & Telemetry Failures

### FM-IW-06 — `G7PresentAbort()` -> `CsmDevLock()` -> `BspService()` -> `G7Accel2dService()` Recursive Stack Overflow & Deadlock
- **Failure (Real Bug Identified in Existing `G7AgxHost.inc`)**:
  In `G7AgxHost.inc`, `G7PresentAbort()` currently acquires
  `CsmDevLock(G7PresentHost->Machine)` *before* clearing `G7PresentHost = NULL`
  and `G7AgxAdmitted = FALSE`. On 16-vCPU SMP, `CsmDevLock()` on BSP spins
  calling `M->Host.BspService(M->Host.Ctx)` -> `G7Accel2dService(H->Machine)`.
  If an AP holds `CsmDevLock` (for example, proxying an NTFS disk write via
  `UefiProxyDiskToBsp`) while `G7Accel2d.Status == PENDING` and `G7Stop` or
  `PowerReleased` triggered:
  1. `G7PresentAbort()` calls `CsmDevLock()` -> spins -> calls `UefiBspService()` -> `G7Accel2dService()`.
  2. `G7Accel2dService()` sees `PENDING`, calls `G7PresentReady()`.
  3. Because `G7PresentHost` is still non-NULL and `!G7PresentActive()`, `G7PresentReady()` recursively calls `G7PresentAbort()` -> `CsmDevLock()` -> **infinite recursion -> UEFI BSP stack overflow -> hard crash & lost NTFS writes!**
  Even when `G7PresentFailAbort()` invokes `G7PresentAbort()` with `G7Stop == FALSE`,
  `G7AgxAdmitted` is still `TRUE` during `CsmDevLock()`, allowing
  `G7Accel2dService()` to submit a *new* batch to an already-faulted GPU right
  before `g7_agx_stop()`.
- **Mitigation (`mu-installed-accel2d.patch`)**:
  - Introduce BSP-only `STATIC BOOLEAN G7AgxAborting;` in `G7AgxHost.inc`.
  - At the very top of `G7PresentAbort()`, check `if (G7AgxAborting) return;`,
    set `G7AgxAborting = TRUE;`, snapshot `Host = G7PresentHost;`, and
    immediately clear `G7PresentHost = NULL; G7AgxAdmitted = FALSE;` *before*
    calling `CsmDevLock()`.
  - Atomically publish `G7_2D_ERR_GPU_FAULT` and `G7_2D_STATUS_FAULT` (if not
    `DISABLED`) before taking `CsmDevLock()`, so any spinning AP breaks out
    immediately while `CsmDevLock()`'s `BspService` spin-wait safely completes
    any in-flight AP `BspDiskReq` (NTFS flush!) with zero recursion and zero
    post-fault GPU submissions.

### FM-IW-07 — Guest WDDM KMD 5-Second `DISPATCH_LEVEL` Spin Hang on Late GPU Abort
- **Failure (Real Bug Identified in Existing `G7Accel2dService.inc`)**:
  `g7w11.sys::g7_2d_sync_op_locked()` spins at `DISPATCH_LEVEL` holding
  `accel2d_lock` for up to 5 seconds waiting for `G7_2D_REG_STATUS` to leave
  `PENDING`/`BUSY`. Currently `G7Accel2dService()` returns early if
  `!G7PresentReady()` without transitioning `Status` from `PENDING` to `FAULT`.
  If the GPU aborted concurrently with a doorbell ring, the guest KMD hangs at
  `DISPATCH_LEVEL` for 5 seconds (risking DPC watchdog bugcheck or stalling
  shutdown).
- **Mitigation (`mu-installed-accel2d.patch`)**:
  - When `G7Accel2dService()` sees `Status == G7_2D_STATUS_PENDING` and
    `!G7PresentActive()`, it triggers `G7PresentAbort()` at most once (only if
    `!G7AgxAborting && G7PresentHost != NULL`) and then acquires
    `G7Accel2dTryDevLock(M)` to unconditionally transition `PENDING -> FAULT`
    with `LastErr = G7_2D_ERR_GPU_FAULT`. The KMD immediately sees `FAULT`,
    latches `a->accel2d = FALSE`, and falls back cleanly to CPU rendering.

### FM-IW-08 — Console (`--live-control`) & Thermal Guard Starvation Under Heavy Accel2D Load
- **Failure**:
  1. Continuous Aero/DWM `accel2d` batches (each 0.5–10 ms on GPU) can delay
     `PollLegacyPower` past the 1.05 s SMC interval if BSP spends long stretches
     servicing back-to-back `UefiBspService()` doorbells without polling power.
  2. When BSP is halted in idle Windows desktop, `G7PresentService()` runs in
     `UefiPollInput()` (under Mu's vector table), whereas `UefiBspService()` is
     only invoked from `CorePollInputAndPresent()` and `CsmVgaWddmMmio()`.
  3. Under `--live-control`, `G7PumpConsole()` moves only 8 bytes per call; if
     an authenticated `maintenance.py` request (`restart` or `status`) races
     against heavy 2D bursts, response latency can spike.
- **Mitigation (`mu-installed-accel2d.patch`)**:
  - `G7Accel2dService()` executes strictly one batch per call (never looping
    indefinitely) so `CorePollInputAndPresent()` always reaches `UefiPollInput()`
    and `G7PumpConsole()`.
  - After a GPU 2D batch completes in `G7Accel2dService()`, if
    `G7PresentHost != NULL` and a power sample is overdue
    (`G7PowerNowNs(H) - H->PowerLastNs >= G7PowerIntervalNs(H)`), refresh
    `PollLegacyPower(H, UefiNowNs(H), FALSE)` (non-sleeping, matching
    `G7DiskIo`) so thermal monitoring and adaptive cooling never lag.
  - Also service any pending `G7Accel2dService()` inside `G7PresentService()`
    before `g7_agx_idle()` so idle firmware polls never leave a queued AP
    doorbell waiting for the next timer/MMIO exit, and never call
    `g7_agx_idle()` while an Accel2D batch is pending.

### FM-IW-09 — `G7MON2` Live-Status Telemetry Misses Early Accel2D GPU Fault
- **Failure**: `mu-agx-live.patch` computes
  `Lost = G7PresentState.Aborted || (G7PresentedFrames != 0 && !G7AgxAdmitted)`.
  If `G7Accel2dService()` hits a fatal GPU fault *before* `G7PresentedFrames > 0`,
  `G7MON2` reports `gpu=0` (normal CPU fallback) instead of `gpu=2` (aborted),
  hiding the GPU fault from USB monitoring (`verify_installed.py`).
- **Mitigation (`mu-installed-accel2d.patch`)**:
  - Latch `STATIC BOOLEAN G7Accel2dFaulted;` in `G7AgxHost.inc` whenever
    `G7Accel2dService()` hits a fatal error, and include `G7Accel2dFaulted` in
    `Lost` inside `PollLegacyPower`'s `G7MON2` HVC reporting.

---

## 4. GPU Hang During Windows Shutdown & NTFS Flush Preservation

### FM-IW-10 — GPU Hang/Timeout During Normal Shutdown Losing Unflushed NTFS Cache
- **Failure**: During `shutdown.exe /r` or Start -> Shut down, Windows tears
  down DWM (`dwm.exe` unregisters/flushes surfaces via `G7_2D_SYNC_FLUSH_ALL` /
  `G7_2D_SYNC_UNREGISTER`) *before* flushing dirty NTFS metadata/journals to
  IDE/NVMe. If G15C stalls during teardown and either hangs BSP indefinitely or
  triggers `G7Stop = TRUE`, `CsmMachineRun` aborts before NTFS flushes, leaving
  a dirty volume or corrupt registry hive on `/dev/nvme0n1p14`.
- **Mitigation**:
  - Both `g7_2d_submit.c` and `g7_present_submit.c` enforce bounded subsecond
    deadlines (`500 ms` + `12,000`-poll counter-stall backstop).
  - On timeout/fault, `G7Accel2dService()` and `G7PresentFrame()` latch
    `G7_2D_STATUS_FAULT` and call deadlock-free `G7PresentAbort()` (powering
    off G15C cleanly) **without ever setting `G7Stop = TRUE`**.
  - Display falls back cleanly to CPU `UefiPresentFb`, `g7w11.sys` falls back
    to CPU rendering, all 16 CPUs stay alive, and persistent NVMe writes remain
    100% operational so NTFS completes its flush and issues clean ACPI/reset exit.
  - On terminal exit, all 15 APs park first (`GxpAffinity == 1`), then
    `CloseLegacyPower(H)` calls `G7PresentAbort()` (`g7_2d_close()`,
    `g7_present_close()`, `agxw_g15_boot_gpu_off()`), releases SMC, and hands
    back to Aura EL2 `hv_g7_shutdown()` -> `nvme_shutdown()` + `usb_dwc3_shutdown()`.

---

## 5. Display Driver Failure, Black Screen & USB Recovery Loss

### FM-IW-11 — Black Screen or Broken Mode Leaving No Interactive Shutdown Path
- **Failure**: Deploying a non-panel driver (`800x600` instead of `1728x1117`),
  a corrupted `g7umd.dll`/`g7w11.sys`, or a DWM crash on the installed desktop
  can leave the MacBook Pro screen black. If USB maintenance (`--live-control`)
  is absent or `G7MAINT.EXE` was removed/unpaired, the operator cannot inspect
  `display`/`status` or issue a clean `maintenance.py restart`, forcing a hard
  power-off that risks dirty NTFS.
- **Mitigation**:
  - Require the `wddm-panel-ps20` driver build (`PANEL=1 PS20=1`, `g7w11.inf`
    patched to `1728x1117x32`) verified by SHA-256 digest.
  - Require `--live-status --live-control` in the installed WDDM firmware plan
    AND require pre-deployment confirmation that `G7MAINT.EXE` + `PAIR.BIN`
    remain installed and authenticated in the offline updated Windows image
    (so `maintenance.py restart` cleanly reboots Windows back to Arch even on
    a completely blank panel).
  - Arch Linux ARM remains the permanent default boot OS; `aura-try` is spent
    before launch, so even a forced power button reset returns directly to Arch
    for instant rollback.

---

## 6. Unsigned Driver Rejection & Test-Signing Failures on Installed Windows 7

### FM-IW-12 — KMCS Rejects `g7w11.sys` (Code 52) or Live `maintenance.py --update-display` Rejects WDDM Package
- **Failure**:
  1. Windows 7 SP1 x64 enforces Kernel-Mode Code Signing (KMCS) and, without
     KB3033929, only accepts SHA-1 Authenticode signatures for kernel drivers.
     If `testsigning` is off in BCD, or the signing cert is missing from
     `LocalMachine\Root` or `LocalMachine\TrustedPublisher`, or `g7w11.cat`
     fails validation, Windows refuses `g7w11.sys` (Code 52) and falls back to
     unaccelerated `VgaSave`.
  2. `tools/console/maintenance.py --update-display` strictly validates an
     existing `G7VBE`/`g7disp` XDDM package (`DISPLAY_STAGE_DRIVER`) and
     rejects `g7w11.inf`/`g7w11.sys`/`g7umd.dll`. Attempting a live USB swap
     from XDDM to WDDM will fail closed.
- **Mitigation**:
  - Perform the XDDM -> WDDM driver switch strictly **offline on a cloned
    snapshot** of the reconstructed 24 GiB Windows image, verifying:
    (a) `bcdedit /enum {current}` shows `testsigning Yes`;
    (b) SHA-1 Authenticode catalog (`g7w11.cat`) + `g7w11.sys` + `g7umd.dll`
        verified via `osslsigncode`;
    (c) cert imported to `Root` and `TrustedPublisher`;
    (d) `pnputil -i -a g7w11.inf` succeeds (`0` or `3010`);
    (e) clean offline boot confirms WDDM 1.1 (`wddm_ver=1105`), 1728×1117,
        Aero Glass, `G7MAINT.EXE` responsiveness, and clean `shutdown /s /t 0`
        before running `overlay_update.py`.
  - Enforce driver manifest & qualification checks inside `wddm_install_plan.py`.

---

## 7. Pre-Flight Qualification Bypass & Provenance Failures

### FM-IW-13 — Promoting Unqualified Firmware/Driver Without J516c RAM-Only Qualification Receipt
- **Failure**: Building an installed deployment plan from a QEMU-only or host
  Metal-only receipt, a failed run, a run with `accel2d.faults > 0`, a run
  without Aero Glass / FL 9_1 / G15C desktop presentation proof, or a run whose
  post-trial disk restoration check failed could push broken code to the
  installed NVMe desktop.
- **Mitigation**: `wddm_install_plan.py` enforces a strict fail-closed
  qualification gate requiring a real bare-metal J516c RAM-only receipt
  (`board70`/`board71` `verified.json` or `j516c.json`) with:
  - `backend == "j516c-ram"`, `os_build == 7601`, `wddm_version >= 1105`
  - `passed is True`, `aero_verified is True`, `glass_verified is True`,
    `fl91_caps_verified is True`, `fl91_fmts_verified is True`
  - `desktop_frames > 0`, `verified_frame_samples > 0` (or `verified > 0`)
  - `accel2d.batches > 0`, `accel2d.ops > 0`, `accel2d.faults == 0`
  - `winsat_mbs > 0` (when present in `verified.json`)
  - `restored.unchanged` covering `"live map"`, `"published data"`, and
    `"base image, GPT and startup files"` (when full `verified.json` is supplied).

---

## 8. COW Map-Bank Corruption, Slot Exhaustion & ESP Staging Failures

### FM-IW-14 — COW Map Corruption, Tail Slot Exhaustion, or Unordered Write/Flush
- **Failure**:
  1. Writing updated `maps.bin` pages *before* writing, flushing, and reading
     back `lines.bin` leaves active map entries pointing to unwritten slots
     (checksum mismatch -> `hv_g7_cow.inc::g7_transfer` stops the session).
  2. Overwriting the *active* COW bank instead of the *inactive* bank destroys
     the previous XDDM generation and risks corrupting both banks on power loss.
  3. Modifying logical line 0 changes the first 64 KiB MBR/boot region, causing
     Aura (`g7_verify(G7_FIRST, 16, g7_boot)`) and `glass7 --check`
     (`seal[80:112]`) to refuse boot.
  4. Insufficient tail slots (`first_slot + line_count >= SLOTS = 130,912`) or
     leaving `< 2048` free slots (`< 128 MiB`) starves Windows NTFS writes on
     first WDDM boot.
  5. Stale snapshot: running the update after the live partition was modified
     (`on-disk map SHA-256 != original_map_sha256`) silently overwrites live
     changes or produces duplicate slots.
- **Mitigation**:
  - `overlay_update.py` rejects line 0 edits, duplicate/out-of-range slots,
    bad base/live digests, and writes strictly to unused tail slots
    `[first_slot, first_slot + line_count)` and inactive map pages (`gen + 1`).
  - `wddm_install_plan.py` independently re-validates `plan.json`, `maps.bin`,
    `lines.bin`, enforces `free_slots_after >= 2048` (128 MiB headroom + 1
    relocation slot), verifies every changed page touches ONLY the inactive
    bank (`pos == orig_active ^ (PAGES * SECTOR)`) and increments generation by
    exactly `+1`, and emits staged apply scripts that verify
    `original_map_sha256` on disk before touching a single sector, flush and
    SHA-256-verify `lines.bin` before publishing any map page, and flush and
    verify final `maps.bin` + `glass7 --check` before arming any boot.

### FM-IW-15 — Unpaired ESP Staging (`aura.bin` / `mu.fd` / `/etc/glass7.sha256`) or ESP Full
- **Failure**: Copying `Glass7/aura.bin` and `Glass7/mu.fd` onto a nearly full
  FAT32 ESP (`/dev/nvme0n1p6`) without first reserving room for
  `Glass7/backup-xddm/` can fail with `ENOSPC` mid-copy, leaving a truncated
  binary or mismatched `/etc/glass7.sha256` so `glass7 --check` fails.
- **Mitigation**:
  - Verify ESP free bytes `>= 2 * (len(aura.bin) + len(mu.fd)) + 16 MiB` before
    staging.
  - Create and SHA-256-verify `Glass7/backup-xddm/{aura.bin,mu.fd,glass7.sha256,maps.bin}`
    first.
  - Stage new ESP files via temp files + `sync` + atomic `mv -T`, update
    `/etc/glass7.sha256` atomically last, and run `sha256sum -c /etc/glass7.sha256`
    and `sudo glass7 --check`.

---

## 9. Rollback Failures — Including Post-Write COW Slot Reuse

### FM-IW-16 — Blind Map Restore After Live WDDM Writes Corrupts Overlay (Slot Reuse Hazard)
- **Failure (Critical `hv_g7_cow.inc` Invariant)**:
  During a live WDDM boot, every guest write to a mapped line `L` in page `P`:
  1. Allocates a free slot `g7_next`, writes data, flushes.
  2. Publishes `generation = g + 2` into the *other* bank of page `P` —
     **overwriting the old `gen = g` XDDM map page!**
  3. Marks the old slot `e.slot` as free (`g7_busy[e.slot] = 0`). Once
     `g7_next` reaches or wraps around `e.slot`, `hv_g7_cow.inc` **reuses and
     overwrites `e.slot`'s 64 KiB payload!**
  Therefore, blindly `dd`-ing back `backup-xddm/maps.bin` after a live WDDM
  boot can:
  - Overwrite the currently active map bank directly (non-atomic crash window),
    AND/OR
  - Point map entries at slots whose 64 KiB contents were overwritten during
    the WDDM session, causing `hv_g7_cow.inc` (`g7_checksum() != e.checksum`)
    to halt Windows on boot!
- **Mitigation (3-Tier Fail-Closed Rollback Protocol in `wddm_install_plan.py`)**:
  - **Pre-rollback integrity gate (all tiers)**: Run strictly from Arch with
    `flock` on `/run/glass7.lock`, verifying board (`apple,j516c`), ESP
    (`/dev/nvme0n1p6`), GPT + seal (`/etc/glass7.binding`), and
    `backup-xddm/rollback_manifest.json` digests before modifying any file or
    sector.
  - **Tier 1 — Zero-Write Instant Inactive-Bank Revert (`current_map == plan.maps`)**:
    When no live WDDM guest writes occurred after staging, overwrite **ONLY**
    the WDDM-written inactive bank pages (`gen = g + 1`) with their exact saved
    pre-update bytes (`gen = g - 1` or all zeros) — **never touching a single
    byte of the untouched XDDM bank (`gen = g`)**. Even a power cut mid-revert
    leaves the intact `gen = g` XDDM bank authoritative; on completion, the 8 MiB
    map region is bit-for-bit identical to `original_map_sha256`.
  - **Tier 2 — Post-Write Non-Destructive Generation-Bumped Bank Rollback**:
    When live WDDM writes *did* occur (`current_map != plan.maps`), first read
    every `(line, slot, checksum)` referenced by `backup-xddm/maps.bin` from
    `/dev/nvme0n1p14` and compute the exact full `live_sha256`.
    If and only if `live_sha256 == backup.live_sha256` (proving zero XDDM data
    slots were overwritten by `g7_next` reuse), write each differing page's
    XDDM slot table at `generation = current_active_gen + 1` into the
    **currently inactive bank** (`current_active_pos ^ (PAGES * SECTOR)`),
    flush, and verify `active_pages()` + `abs(gen_a - gen_b) == 1` +
    `live_sha256`. The previous active generation is never overwritten!
  - **Tier 3 — Clobbered-Slot Fail-Closed Recovery**:
    If `live_sha256 != backup.live_sha256` (at least one XDDM slot was reused
    and overwritten during the WDDM boot), **FAIL CLOSED**: refuse map-only
    rollback so we never publish a broken map, report the exact clobbered
    `(line, slot)` list, and require restoring those slots (or the full
    partition backup) from the off-partition XDDM backup before re-running
    rollback verification.
  - **Firmware ESP Rollback (all tiers)**: Atomically restore
    `Glass7/backup-xddm/{aura.bin,mu.fd}` -> `Glass7/{aura.bin,mu.fd}` and
    `Glass7/backup-xddm/glass7.sha256` -> `/etc/glass7.sha256`, verify
    `sha256sum -c /etc/glass7.sha256`, verify `aurora-bless --get-boot`, and
    verify `sudo glass7 --check` passes cleanly.

---

## 10. Verification & Qualification Boundary

Per `AGENTS.md`, Wave 1 verification is strictly offline (zero touches to
`/dev/cu.usbmodem*` or live J516c hardware) and produces the verifiable,
repeatable E2E artifact `<OUT_DIR>/installed_wddm_plan_e2e.json`:
1. `git apply --check` of `installed-wddm-profiles.patch` directly against the
   Glass7 repository (zero mutations to tracked files).
2. Full scratch copy of `firmware/` into `<OUT_DIR>/fw-copy/`,
   applying `installed-wddm-profiles.patch`, installing
   `mu-installed-accel2d.patch`, and running real `prepare.py` end-to-end
   against the authenticated pinned Mu export
   (`<MU_EXPORT>`), `AuroraSilicon`, and the real
   compiled G15C present shader bundle — for BOTH:
   - `--live-status --live-control --wddm-irq --accel2d --agx-present`
   - `--live-status --wddm-irq --accel2d --agx-present` (without `--live-control`)
   plus negative-control CLI rejections (`--agx-triangle` with `--live-status`,
   `--accel2d` without `--wddm-irq`, `--accel2d` with `--fast-display`,
   `--live-status` with `--trial-console`, `pair.py` with `--live-status --trial-capture`).
3. Real ARM64 COFF `G7Agx.lib` + PE32+ EFI closed-link probe (`lld-link`), plus
   C syntax/semantic/memory-budget audit of composed `AuroraCsmUefiHost.c`,
   `AuroraCsmMachine.h`, `AuroraCsmDevices.c`, `G7AgxHost.inc`,
   `G7Accel2d.inc`, `G7Accel2dService.inc`, and `G7PresentFrame.inc`.
4. Real `wddm_install_plan.py` E2E against `board70` `verified.json` + negative
   controls (bad/non-J516c receipt, faulted `accel2d`, Mode 6 `combined`
   `desktop.json`, low slot headroom, ESP space shortage) AND full synthetic
   COW map + data slot simulation proving:
   - Tier 1 zero-write inactive-bank revert (bit-for-bit identical to original XDDM map without touching active bank)
   - Tier 2 post-write generation-bumped inactive-bank rollback (valid under `overlay_update.py::active_pages()`, `hv_g7_cow.inc`, and `glass7 --check`, reconstructing exact `live_sha256` without overwriting the active bank)
   - Tier 3 clobbered-slot detection & fail-closed refusal!
