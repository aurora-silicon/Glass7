# Glass7 Upstream Consolidation & Mu/Aura Patch Integration Plan

- **Audit date:** 2027-01-01
- **Target repositories (read-only audited):**
  - `Glass7`: branch `fix/glass7-interpreter-staging` at `2b1a3ce7798de10038d3f9a6051089756a1e8d0b` (`origin/unified-windows` at `3556964966fafa3c9ef7eb5fcb866f7f9526c7f1`)
  - `mu`: branch `feat/legacy-csm-unification` at `f7f88f02b73211e4451894990981be99b3d84dab`
  - `aura`: branch `fix/j516c-csm-spin-confirm` at `86311c2a`
- **Verification artifacts generated:**
  - Hygiene scanner: `docs/upstream/check_public_hygiene.py`
  - Hygiene JSON report: `<OUT_DIR>/hygiene_report.json`
  - Upstream Mu patch series: `<OUT_DIR>/upstream-patches/mu/` (7 patches)
  - Upstream Aura patch series: `<OUT_DIR>/upstream-patches/aura/` (8 common + 4 trial-profile + 3 installed-profile patches)
  - Patch verification JSON report: `<OUT_DIR>/patch_verify_report.json`

---

## 1. Glass7 Branch Consolidation Audit (`fix/glass7-interpreter-staging` vs `origin/unified-windows`)

### 1.1 Branch Topology & Working-Tree Status

| Metric | Observed Value |
| --- | --- |
| Current branch (`HEAD`) | `fix/glass7-interpreter-staging` (`2b1a3ce7798de10038d3f9a6051089756a1e8d0b`) |
| Upstream default branch (`origin/unified-windows`) | `3556964966fafa3c9ef7eb5fcb866f7f9526c7f1` (`Merge pull request #1 from aurora-silicon/feat/glass7-nt6-bringup`) |
| `git merge-base origin/unified-windows HEAD` | `3556964966fafa3c9ef7eb5fcb866f7f9526c7f1` (exact match to `origin/unified-windows`) |
| Commits ahead (`origin/unified-windows..HEAD`) | **79 linear commits** (0 merge commits) |
| Commits behind (`HEAD..origin/unified-windows`) | **0 commits** (strict fast-forward descendant; **0 merge conflicts**) |
| Aggregate diff (`origin/unified-windows..HEAD`) | `248 files changed, 90,607 insertions(+), 362 deletions(-)` |
| Tracked files (`git ls-files`) | 401 files |
| Working tree (`git status --short`) | Clean (only `.gitignore`d `.DS_Store`, `build/`, `__pycache__/`; 0 stashes) |

### 1.2 Other Local Branches in `Glass7`

| Local Branch | Tip SHA | Status vs `origin/unified-windows` & `HEAD` | Recommended Action |
| --- | --- | --- | --- |
| `unified-windows` | `3556964` | Tracks `origin/unified-windows` (0 ahead, 0 behind). | Fast-forward or merge consolidated branch here after hygiene fix. |
| `feat/glass7-nt6-bringup` | `e21aeb4` | Already merged into `origin/unified-windows` via PR #1 (`[origin/feat/glass7-nt6-bringup: gone]`). | Delete stale local branch (`git branch -d feat/glass7-nt6-bringup`). |
| `docs/glass9x-scope` | `c021eec` | **1 unmerged commit** on pre-bringup `README.md` (`95, 98, 98 SE and Me` / `NT 5`). `git merge-tree HEAD docs/glass9x-scope` reports a content conflict in `README.md`. Current `HEAD` already rewrote `README.md` line 131 to mention Glass9x (`Windows 95, 98 SE and Me`) and GlassXP (`Windows 2000 and XP`). | Drop branch (or manually add `98, ` to `README.md:131` if desired), then `git branch -D docs/glass9x-scope`. |

### 1.3 Complete Categorization of All 79 Commits (`origin/unified-windows..HEAD`)

All 79 commits partition cleanly into **9 chronological engineering epics** (with zero interleaved merges):

| Epic | Commits | Count | Date Span | Scope & Key Changes |
| --- | --- | ---: | --- | --- |
| **E1. SMP Translation & 16-Core EL1 Shadow Paging** | `4b0339f`, `09c276f`, `52bf420`, `dc97fdd`, `1f01efc`, `6cbdead`, `9ebbf1e`, `969ea9e`, `01efdab`, `eb5f710`, `7c1ad70`, `55fa8fe`, `c2813a8`, `76763dd` | 14 | 2026-12-30 – 2026-12-31 | Opt-in 2-CPU & 4/8/12/16-core physical SMP JIT (`dual-jit.patch`, `physical-jit.patch`, `nt6-physical.patch`, `smp-fetch.patch`), thermal idle-share redistribution, EL1 4 KiB shadow paging (`physical-hwmmu.patch`), firmware timer & Ctrl-] serial exit, and J516c hardware receipts (`docs/hardware.md`, `docs/j516c.md`). |
| **E2. J516c Built-In Trackpad, PS/2 Wheel & Standalone NVMe COW** | `8c1bbf6`, `73692de`, `ce1da2b`, `86948c1`, `2209482`, `e7a86f7`, `53601bf`, `177da67`, `20fb002`, `b1a045d`, `23f4a3b` | 11 | 2026-12-31 | MTP PM2 AFE reset (`j516c-trackpad.patch`, `aura-j516c-trackpad.patch`), Win7 20/40/60 Hz PS/2 wheel probe (`ps2-wheel.patch`), fenced read-only & persistent COW NVMe boot from Arch (`firmware/nvme/`), native 30-bit panel output, early AC cooling, and DVFS + `G7TIME` trial telemetry. |
| **E3. G15C Desktop Presentation & USB Maintenance Console** | `eb40905`, `5da5ebe`, `e46091e`, `f1f0183`, `31e84f8`, `66a7da2`, `8c16265`, `8c401d3`, `62001da`, `8058652` | 10 | 2026-12-31 | Offline Mesa AGX3B desktop conversion compute shader (`g7_present.comp`), live G15C presentation (`G7PresentFrame.inc`), dirty-band/narrow-copy optimization, USB COM1 bench & installed `--live-status` / `--live-control` maintenance (`tools/console/`), and persistent G15C presentation qualification. |
| **E4. Windows 7 XDDM Display Stack & Offline Overlay Planner** | `f3370a1`, `1008d75`, `d8b5cc5` | 3 | 2026-12-31 | Test-signed `G7VBE.SYS` + `G7DISP.DLL` XDDM display stack (`drivers/graphics/vbe/`, `vbe.patch`, `vbe-bar.patch`) qualified at 1280×800 / 1728×1117 / 1920×1080, plus offline COW overlay planner (`firmware/nvme/overlay_update.py`). |
| **E5. Hosted Aero Lab & WDDM 1.1 Miniport / CPU D3D9 Bring-Up** | `6aed961`, `b3200b1`, `f88e833`, `2c8a90f`, `4fbbbc7`, `bcfdaa2`, `2e0b76b`, `702caa4`, `1b454a5`, `0911f82`, `5f62234` | 11 | 2026-12-31 | Hosted SVGA3D/DXVK Aero lab (`tools/aero/`), `G7D3D`/`G7D11`/`G7WDDM`/`D3DCHECK` probes, WDDM 1.1 miniport (`g7w11.sys`) + UMD (`g7umd.dll`) + `wddm-irq.patch`, software PS 2.0 rasterization, and `drivers/graphics/wddm/receipt.py`. |
| **E6. Native G15C Triangle Queue, Shared-Job Combined Mode & Mesa SM2 Compiler** | `568553e`, `0ba666c`, `2c82cb6`, `35a44a5`, `350e236`, `5cb44df`, `f1c7399`, `50e4eff`, `8feacee`, `f8f7c85`, `6481ea7`, `7060fc0`, `4c8cb6f`, `2d0c6fd`, `76e3d00`, `abc6a81`, `b886e75`, `bf6edad`, `c561199`, `8206b2f`, `d5ac19e`, `5291e5f`, `90e259e`, `a72e87a` | 24 | 2026-12-31 | Fenced RAM-only G15C triangle queue (`G7Triangle*.inc`), shared single-context `VM_present` + `VM_render` (`g7_agx_shared_job.c`, `verify_combined.py`), 128 MiB VidMm aperture, 2D linear + 2× anisotropic filtering, 8-texture + depth/stencil, D3D9 HWVP, and offline Mesa D3D9 SM2 translator (`tools/agx-shaders/`). |
| **E7. Windows 7 SP1 Feature Level 9_1 & Live Aero Glass** | `efbd93e`, `22aebc7` | 2 | 2027-01-01 | Complete FL 9_1 caps/16-entry `FORMATOP`/sRGB/cubemap/volume/SM 1.x, `DxgkDdiRender` redirected DWM composition, fast Aero/WinSAT software rasterization, `--aero` packaging, and genuine `winsat dwm` + live Aero Glass verification on QEMU, Aurora Metal CSM, and J516c. |
| **E8. Track A — AuroraCsm ARM64 NEON SSE/SSE2/SSE3 JIT** | `25e20a8` | 1 | 2027-01-01 | `JIT_SSE_NEON_FAILURE_MODES.md` + `jit-sse-neon.patch`: 16 pinned XMMs (`V16..V31`), exact NEON lowering for SSE/SSE2/SSE3, and 64-instruction `JitPrescanFlagLiveness` fix (4,198/4,198 differential passes; 4.02× `winsat dwm` speedup on Metal CSM). |
| **E9. Track B — Native G15C & Metal GPU 2D/Quad/Blur8 Offload & IRQ Fence Fix** | `e8d72a8`, `049d1b9`, `2b1a3ce` | 3 | 2027-01-01 | Pure-integer BAR2 `+0x610..+0x63C` ABI (`accel2d_abi.h`), 3 deterministic AGX3B compute shaders + Metal twin, freestanding G15C submitter (`g7_2d_submit.c`), WDDM KMD/UMD batching + Win32k/VRAM coherency + `G7InterruptRoutine` ack-before-read TDR fix, BSP-only `G7Accel2dService.inc`, and verified J516c `board70` results (`12,301.40 MB/s` `winsat dwm`, 4,798 batches / 37,375 ops, 0 faults). |

### 1.4 Step-by-Step Safe Consolidation Procedure

> **Pre-Merge Blocking Gate:** Resolve the **3 HIGH/MEDIUM hygiene findings** in `firmware/agx/present/compile_2d.py` (Section 2.2) BEFORE merging or pushing `fix/glass7-interpreter-staging` to `unified-windows`. Do NOT rewrite published history on `origin/unified-windows` (`3556964`).

#### Option A (Recommended — Preserve Hardware Provenance History, Zero Rebase Risk)

Because `docs/hardware.md` and `drivers/graphics/wddm/AERO_NOTES.md` cite milestone progression across the 79 clean linear commits and `origin/unified-windows` has zero divergent commits, preserving history via fast-forward or `--no-ff` merge after a single hygiene/cleanup commit is the safest path:

1. **Create a safety backup ref** (non-destructive):
   ```sh
   git -C Glass7 branch backup/pre-consolidation-20270101 HEAD
   ```
2. **Apply pre-merge hygiene remediation** (on `fix/glass7-interpreter-staging`):
   - Edit `firmware/agx/present/compile_2d.py` to remove `DEFAULT_MESA_SRC` (hardcoded local volume path) and `DEFAULT_MESA_CACHE` (hardcoded temp cache path), making `--mesa-src` required (matching `compile_present.py`) and defaulting `--mesa-cache` to a `tempfile` or required argument.
   - Optionally remove workstation-specific Homebrew Miniforge Python fallback in `tools/agx-shaders/compiler.py:140` (LOW finding).
   - Commit hygiene fix + `docs/upstream/{check_public_hygiene.py,UPSTREAM_CONSOLIDATION_PLAN.md,TEST_CLEANUP_AUDIT.md}`.
3. **Run public hygiene gate (must exit 0)**:
   ```sh
   python3 -B Glass7/docs/upstream/check_public_hygiene.py --strict
   ```
4. **Verify build & E2E sanity**:
   ```sh
   make -C Glass7 all desktop-x64 drivers-x64 vbe-x64 aero-x64
   ```
5. **Merge into `unified-windows` cleanly**:
   ```sh
   git -C Glass7 checkout unified-windows
   git -C Glass7 merge --ff-only origin/unified-windows
   git -C Glass7 merge --no-ff fix/glass7-interpreter-staging \
     -m "Merge fix/glass7-interpreter-staging: 16-core SMP, NVMe, XDDM/WDDM Aero, NEON JIT & G15C Accel2D"
   ```
6. **Prune obsolete local branches** (after verifying remote push / PR merge):
   ```sh
   git -C Glass7 branch -d feat/glass7-nt6-bringup
   # Optional: incorporate '98, ' into README.md:131 first if desired, then:
   git -C Glass7 branch -D docs/glass9x-scope
   ```

#### Option B (Optional Curated 9-Epic Rebase/Squash for Compact Upstream PR)

If maintainers prefer a compact 9-commit history on `unified-windows` (1 commit per epic E1..E9 above, plus 1 hygiene/audit commit) instead of 79 commits:
- Create a fresh branch `consolidate/unified-windows-epics` from `fix/glass7-interpreter-staging` (never overwrite the original branch before verification).
- Run `git rebase -i 3556964` squashing each epic's docs-only follow-ups into its feature commit (E1..E9 = 9 clean commits), verifying `git diff fix/glass7-interpreter-staging..consolidate/unified-windows-epics` is **empty** (except the intentional hygiene fix in `compile_2d.py` / `compiler.py`).
- Run `check_public_hygiene.py --strict`, then fast-forward `unified-windows` to `consolidate/unified-windows-epics`.

---

## 2. Public Hygiene & Privacy Scan (`check_public_hygiene.py`)

### 2.1 Execution Summary

Command run against `Glass7` at `2b1a3ce7798de10038d3f9a6051089756a1e8d0b`:

```sh
python3 -B Glass7/docs/upstream/check_public_hygiene.py \
  --json <OUT_DIR>/hygiene_report.json
```

| Check Category (`Glass7/AGENTS.md`) | Real Findings | False Positives | Status |
| --- | ---: | ---: | --- |
| Windows media / firmware blobs / private dumps / generated binaries (`.iso`, `.wim`, `.fd`, `.bin`, `.exe`, `.sys`, `.dll`, `.dmp`, `g7_private.h`, `g7_payload.h`, `g7_bench.h`) | 0 | 0 | **CLEAN** |
| Tracked binary metadata (`docs/assets/glass7-aero.png`, 1,109,564 B) | 0 | 1 | **CLEAN** (C2PA provenance chunk only; 0 EXIF/personal IDs) |
| Windows 5×5 product keys | 0 | 0 | **CLEAN** |
| Signing private keys / certificates / API tokens (`.pfx`, `.key`, `.pem`, `.cer`, PEM headers) | 0 | 0 | **CLEAN** |
| Hardcoded local DDK / WDK / SDK paths | 0 | 0 | **CLEAN** (`drivers/graphics/wddm/Makefile` requires `WDK`/`SDK` vars) |
| Sibling Glass project or private board-lab directory paths (relative sibling repo or board-lab roots) | 0 | 1 | **CLEAN** |
| Personal Unix paths (local volume, user-home, or private temp roots) | **1 HIGH** | 2 | **ACTION REQUIRED** |
| Hardcoded temp lab cache paths | **2 MEDIUM** | 0 | **ACTION REQUIRED** |
| Workstation-specific package-manager fallback paths (Homebrew Caskroom or conda) | **1 LOW** | 0 | **RECOMMENDED CLEANUP** |
| MAC addresses / BSSIDs (colon format & 6-byte hex arrays) | 0 | 6 | **CLEAN** |
| Private IPv4 (RFC1918 / APIPA / CGNAT) & local IPv6 (`fe80::`, `fc00::/7`) | 0 | 46 | **CLEAN** |
| USB serial device paths (`/dev/cu.*`), literal `PARTUUID=`, hardcoded SSID/PSK literals, personal emails / `.local` hosts | 0 | 3 | **CLEAN** |
| **TOTAL (401 tracked files)** | **4 (1H, 2M, 1L)** | **59** | **EXIT 1 — 3 blocking lines in 1 file** |

### 2.2 Every Real Finding (Action Required Before Public Push)

| # | Severity | Category | File & Line | Matched Value | Remediation |
| --- | --- | --- | --- | --- | --- |
| 1 | **HIGH** | `personal_lab_path` | `firmware/agx/present/compile_2d.py:35` | `<LAB_DIR>/mesa` (hardcoded local volume path) | Remove `DEFAULT_MESA_SRC`; make `--mesa-src` a `required=True` CLI argument (matching `compile_present.py` and `compile_g15c_render.py`). |
| 2 | **MEDIUM** | `private_tmp_path` | `firmware/agx/present/compile_2d.py:6` | `<TMP_CACHE>/mesa-cache` (hardcoded temp path) | Replace concrete temp docstring path with generic placeholder (e.g., `"--mesa-cache DIR"`). |
| 3 | **MEDIUM** | `private_tmp_path` | `firmware/agx/present/compile_2d.py:36` | `<TMP_CACHE>/mesa-cache` (hardcoded temp path) | Remove `DEFAULT_MESA_CACHE`; require `--mesa-cache` or default to a fresh `tempfile.TemporaryDirectory()`. |
| 4 | **LOW** | `workstation_tool_path` | `tools/agx-shaders/compiler.py:140` | `<HOMEBREW_CASKROOM_PYTHON>` (workstation Miniforge path) | Remove workstation-specific Miniforge Caskroom path; keep `MESA_PYTHON`, `sys.executable`, `shutil.which("python3")`, `/usr/bin/python3` (matching `compile_present.py`). |

### 2.3 Categorized False Positives (All 59 Verified Benign — Full List in `hygiene_report.json`)

1. **Hygiene self-test denylist (2):** `tools/stage/test_e2e.py:347` (hygiene denylist of local volume, user-home, and private-temp path prefixes) — verifies staged receipts never leak personal paths.
2. **Failure-mode policy citations (4):**
   - `drivers/wifi/FAILURE_MODES.md:84` (relative sibling GlassXP path — documents prohibition on sibling repo dependencies).
   - `drivers/network/FAILURE_MODES.md:78` (`00:00:00:00:00:00` — documents malformed APROM all-zero MAC guard).
   - `drivers/wifi/FAILURE_MODES.md:44` (×2) and `tools/lab/network.md:15` (`169.254.0.0` — RFC 3927 APIPA prefix documentation).
3. **Synthetic host-emulation test fixtures (51):**
   - `drivers/network/verify_network.py` (6 private IPv4 hits at lines 964, 966, 2029, 2030, 2051: synthetic QEMU SLIRP subnet, mock RFC1918 subnet, and synthetic APIPA test fixtures).
   - `drivers/wifi/e2e_host_test.c` (37 private IPv4 hits at lines 821, 822, 837, 845, 854, 870, 878, 932, 960, 976, 1027, 1125: synthetic `net_add_adapter()` mock adapters testing privacy redaction and APIPA rejection).
   - `firmware/radio/verify_radio.py` (5 synthetic locally-administered 6-byte MAC/BSSID test fixtures at lines 712, 899, 900, 901, 954; plus 3 mock USB serial paths under generic `/dev/cu.usbmodem` mock stubs at lines 1154, 1164, 1166).
4. **Public README PNG asset metadata (1):**
   - `docs/assets/glass7-aero.png`: contains a 21,881-byte `caBX` C2PA provenance manifest (`ChatGPT`/`gpt-image`, OpenAI Media Service API, Trufo C2PA Claim Signing CA). Zero EXIF, GPS, personal paths, or host identifiers. (Optional: strip `caBX` chunk to save 21 KiB, not a privacy blocker.)
5. **Other non-flagging benign items confirmed during audit:**
   - Standard driver versions (`1.0.0.0`, `8.15.1.1`, `8.16.1.24`), ASN.1 catalog/EKU OIDs (`1.3.6.1.*`), RFC 2132 DHCP magic cookie (`99.130.83.99`), Windows batch sleep idiom (`ping -n ... 127.0.0.1`), documented J516c Arch partition layout (`/dev/nvme0n1p6`, `/dev/nvme0n1p14` in `firmware/nvme/glass7` & `standalone.md`), and public upstream attribution comments (`Adapted from GlassXP (Acelogic)`).

---

## 3. Upstream Patch Series for `mu` and `aura`

All patches were ported against fresh `git archive` extracts (zero mutations to `mu` or `aura`) and verified with `git apply --check --whitespace=nowarn` (full machine-readable log in `<OUT_DIR>/patch_verify_report.json`).

### 3.1 `mu` Upstream Patch Series (`feat/legacy-csm-unification`, base `f7f88f0`)

Directory: `<OUT_DIR>/upstream-patches/mu/`  
Verification tree: `<OUT_DIR>/mu-check/`  
**Sequential verification result: 7 / 7 PASS (`exit=0`)**

| # | Upstream Patch File | Source in `Glass7` | Target File(s) in `mu` | Seq `--check` | Standalone `--check` | Notes & Porting Details |
| --- | --- | --- | --- | ---: | ---: | --- |
| 1 | `0001-AuroraCsm-jit-sse-neon.patch` | `firmware/jit-sse-neon.patch` | `Silicon/.../AuroraCsm/AuroraCsmJitA64.c` | **0** | **0** | Direct repo-relative port. Raises `JIT_NUM_PINNED_XMMS` 8→16 (`V16..V31`), adds NEON SSE/SSE2/SSE3 lowering, fixes 64-insn `JitPrescanFlagLiveness` boundary. |
| 2 | `0002-AuroraCsm-vbe-dispi-lock-and-reset.patch` | `firmware/vbe.patch` | `Silicon/.../AuroraCsm/AuroraCsmDevices.c` | **0** | **0** | Direct repo-relative port. Locks DISPI geometry snapshot before `PresentFb`, resets virtual stride/offset on VBE re-enable, marks dirty on `BgaIndex == 6`. |
| 3 | `0003-AuroraCsm-vbe-bar2-dispi-mmio.patch` | `firmware/vbe-bar.patch` | `AuroraCsmMachine.h`, `AuroraCsmDevices.c`, `AuroraCsmMmu.c` | **0** | **0** | Direct repo-relative port. Exposes stdvga BAR2 (`0xFEBC0000`, 4 KiB) with DISPI MMIO at `+0x500..+0x514`. |
| 4 | `0004-AuroraCsm-wddm-bar2-irq-fence.patch` | `firmware/wddm-irq.patch` | `AuroraCsmMachine.h`, `AuroraCsmDevices.c`, `AuroraCsmMmu.c` | **0** | 1 *(needs 0003)* | Direct repo-relative port stacked on `0003`. Adds BAR2 `+0x600..+0x60C` (`'G7W1'`), PCI `INTA#`→APIC GSI 10 (`CSM_IRQ_VGA`), and 60 Hz VSync tick. |
| 5 | `0005-AuroraCsm-accel2d-bar2-hooks.patch` | `firmware/agx/present/{desktop.py,G7Accel2d.inc,G7Accel2dService.inc}` + `drivers/graphics/wddm/accel2d_abi.h` | `AuroraCsmMachine.h`, `AuroraCsmDevices.c`, `AuroraCsmUefiHost.c`, plus new `accel2d_abi.h`, `G7Accel2d.inc`, `G7Accel2dService.inc` | **0** | 1 *(needs 0004)* | Strictly gated behind `#ifdef G7_ACCEL2D` so default Mu builds have zero behavioral or ABI change. Wires BAR2 `+0x610..+0x63C` dispatch + post-unlock BSP kick / AP wake + `UefiBspService` hook. |
| 6 | `0006-AuroraCsm-j516c-trackpad-pm2-afe-reset.patch` | `firmware/j516c-trackpad.patch` | `AuroraCsm/AuroraCsmBridgeDeps.c`, `AuroraBios/AuroraMtpInput.c` | **0** | **0** | Clean upstream port replacing Glass7's temporary `Glass7Mtp.inc` file copy with `#define AURORA_CSM_MTP_PM2_RESET` in `AuroraCsmBridgeDeps.c` + `#if defined(AURORA_CSM_MTP_PM2_RESET) && !defined(AURORA_BIOS_HOST_TEST)` guards in `AuroraMtpInput.c`, keeping AuroraBios firmware setup and host tests 100% unchanged. |
| 7 | `0007-AuroraCsm-ps2-wheel-nt6-probe.patch` | `firmware/ps2-wheel.patch` | `AuroraCsmMachine.h`, `AuroraCsmDevices.c` | **0** | **0** | Clean upstream port for Win7 20/40/60 Hz + Get ID wheel probe, `MouseResolution` persistence, and 4-byte wheel queue-space guard. *Conflict note:* Glass7's 1-line `AuroraCsmUefiHost.c` `[INPUT] ... id=%u` log hunk targeted a debug line injected by `Tools/LegacyCsm/volatile.patch` (absent in raw `AuroraCsmUefiHost.c`), so it is intentionally omitted from patch 0007 to avoid perturbing `Tools/LegacyCsm/volatile.patch` / `export.py` hashes. |

**Compile/syntax verification on fully patched `mu-check` (`0001`..`0007` applied):**
- `clang -fsyntax-only -DAURORA_CSM_HOST -I$CSM AuroraCsmJitA64.c` → **PASS (exit 0)**
- `clang -fsyntax-only -DAURORA_CSM_HOST -I$CSM AuroraCsmDevices.c` → **PASS (exit 0)**
- `clang -fsyntax-only -DAURORA_CSM_HOST -I$CSM AuroraCsmMmu.c` → **PASS (exit 0)**
- `clang -fsyntax-only -DAURORA_CSM_HOST -DG7_ACCEL2D -I$CSM AuroraCsmDevices.c` → **PASS (exit 0)**

> **Post-Merge `mu` Pin Update:** Once `0001`..`0007` land in `mu`, re-export the J516c `nt5` profile via `Tools/LegacyCsm/export.py` and update `PIN` and `RECEIPTS["nt5"]` in `Glass7/firmware/prepare.py`, `Glass7/firmware/agx/compose.py`, and `Glass7/tools/lab/session.py`, then drop the corresponding redundant overlay patches from `prepare.py`.

### 3.2 `aura` Upstream Patch Series (`fix/j516c-csm-spin-confirm`, base `86311c2a`)

Directory: `<OUT_DIR>/upstream-patches/aura/`  
Verification trees: `<OUT_DIR>/aura-check/` (trial branch) and `<OUT_DIR>/aura-check-installed/` (installed branch)

#### Common Base Series (`0001`..`0008`) — **8 / 8 PASS (`exit=0`)**

| # | Upstream Patch File | Source in `Glass7` | Target File(s) in `aura` | Seq `--check` |
| --- | --- | --- | --- | ---: |
| 1 | `0001-aura-serror.patch` | `firmware/aura-serror.patch` | `src/hv/windows/hv_exc.c` | **0** |
| 2 | `0002-aura-j516c-trackpad.patch` | `firmware/aura-j516c-trackpad.patch` | `hv.h`, `hv.c`, `hv_exc_sysreg.c`, `hv_csm_smc.c` | **0** |
| 3 | `0003-aura-nvme.patch` | `firmware/nvme/aura-nvme.patch` | `hv_xfer.h`, `hv_xfer.c`, `hv.c` | **0** |
| 4 | `0004-aura-standalone.patch` | `firmware/nvme/aura-standalone.patch` | `hv_xfer.h`, `hv_xfer.c`, `hv.c` | **0** |
| 5 | `0005-aura-native-display.patch` | `firmware/nvme/aura-native-display.patch` | `src/hv/windows/hv.c` | **0** |
| 6 | `0006-aura-j516c-cooling.patch` | `firmware/nvme/aura-j516c-cooling.patch` | `src/hv/windows/hv_csm_smc.c` | **0** |
| 7 | `0007-aura-thermal-trial.patch` | `firmware/nvme/aura-thermal-trial.patch` | `src/hv/windows/hv_csm_smc.c` | **0** |
| 8 | `0008-aura-g7-nvme-includes.patch` | `firmware/nvme/hv_g7_{agx,console,cow,disk,local,ram}.inc` | Adds all 6 `src/hv/windows/hv_g7_*.inc` files cleanly via `git apply` | **0** |

#### Mutually-Exclusive Profile Branches After `0008`

Per `Glass7/firmware/nvme/standalone.md`, the remaining Aura patches split into two mutually-exclusive operational profiles:

- **Profile Branch A — Disposable RAM Trial / COM1 Console / AGX Present / RAM Seed** (`aura/profile-trial/`): **4 / 4 PASS (`exit=0`, 12/12 cumulative)**
  - `0009a-aura-j516c-dvfs.patch` (`exit=0`)
  - `0010a-aura-console.patch` (`exit=0`) — switches `hv_g7_local.inc` from `hv_g7_cow.inc` to `hv_g7_ram.inc` (RAM-only) and wires `G7C1` COM1 HVC.
  - `0011a-aura-agx-present.patch` (`exit=0`)
  - `0012a-aura-ram-seed.patch` (`exit=0`) — hooks `hv_g7_stage_seed()` in `src/payload.c`.

- **Profile Branch B — Installed Persistent Desktop / Live Status / Paired USB Maintenance / Installed AGX Present** (`aura/profile-installed/`): **3 / 3 PASS (`exit=0`, 11/11 cumulative)**
  - `0009b-aura-live-status.patch` (`exit=0`) — retains persistent `hv_g7_cow.inc`, adds `hv_g7_monitor_poll`/`hv_g7_monitor_sample`.
  - `0010b-aura-live-control.patch` (`exit=0`) — adds authenticated `G7C1` maintenance channel.
  - `0011b-aura-agx-present.patch` (`exit=0`)

- **Verified Cross-Branch Conflict (`profile-trial` vs `profile-installed`):**
  Applying `profile-installed/0009b-aura-live-status.patch` on top of `profile-trial/` fails with `exit=1` at:
  - `src/hv/windows/hv_xfer.h:118` (adjacent prototype declarations)
  - `src/hv/windows/hv.c:2737` (duplicate `hv_g7_console_reserve` call)
  - `src/hv/windows/hv_exc_sysreg.c:1070` (`HV_CSM_CTL_OP_POWER` dispatches `hv_g7_dvfs_sample` vs `hv_g7_monitor_sample`)
  - `src/hv/windows/hv_g7_local.inc:11` (`hv_g7_ram.inc` + `G7_TRIAL_CAPTURE` vs `hv_g7_cow.inc` + `G7_LIVE_STATUS`)
  - **Upstream Unification Guidance for `aura`:** Land `0001`..`0007` directly as general-purpose J516c hypervisor improvements (note: `0003`/`0004` reference `hv_g7_disk.inc`/`hv_g7_local.inc`, which depend on private machine-bound headers `g7_private.h` and `g7_payload.h` — keep private headers out of Git and gate `hv_g7_*.inc` inclusion behind a `GLASS7_STANDALONE=1` / `G7_TRIAL_CONSOLE` vs `G7_LIVE_STATUS` build flag so both branches unify cleanly into one upstream `aura` source tree without overlapping patches!).

---

## 4. Recommended Cross-Repo Upstream Merge Order

1. **`Glass7` (pre-merge hygiene + consolidation):** Fix `compile_2d.py` (and optionally `compiler.py:140`), run `check_public_hygiene.py --strict` (verify exit 0), consolidate `fix/glass7-interpreter-staging` → `unified-windows`.
2. **`mu` (`feat/legacy-csm-unification` → PR):** Apply `0001`..`0007`, run EDK2 AArch64 build for J516c (`--with csm --without storage --without wireless`) and AuroraBios host tests to verify zero regressions.
3. **`aura` (`fix/j516c-csm-spin-confirm` → PR):** Land `0001`, `0002`, `0005`, `0006`, `0007` (clean board-level SError, MTP AFE, native display, and cooling improvements) first; then unify `0003`/`0004`/`0008` + Branch A/B under build-time `#ifdef G7_TRIAL_CONSOLE` vs `#ifdef G7_LIVE_STATUS` guards.
4. **`Glass7` (follow-up pin bump & test cleanup):** Update `PIN`/`RECEIPTS["nt5"]` in `prepare.py` / `compose.py` / `session.py` to the merged `mu` commit, retire upstreamed `Glass7/firmware/*.patch` overlays, and execute the approved test-suite cleanup batches from `docs/upstream/TEST_CLEANUP_AUDIT.md`.
