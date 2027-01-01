# Glass7 Test Suite Cleanup Audit

- **Audit date:** 2027-01-01
- **Repository:** `Glass7` (`fix/glass7-interpreter-staging`, commit `2b1a3ce7798de10038d3f9a6051089756a1e8d0b`)
- **Governing Policy (`<WORKSPACE_ROOT>/AGENTS.md` & `Glass7/AGENTS.md`):**
  - *Highly prefer E2E tests as the sole testing mechanism.*
  - *Remove low-signal unit tests that would not catch a real bug missed by the existing E2E tests.*
  - *Establish the actual E2E coverage before removing a test, and preserve tests that catch distinct real failures.*
  - *Fan test cleanup out across parallel subagents with separate file ownership.*

---

## 1. Executive Summary

Across all 401 tracked files in `Glass7`, **76 files** belong to verification harnesses, receipt validators, guest E2E probes, or host-emulated unit/integration tests.

| Audit Classification | File Count | Total LOC | Action |
| --- | ---: | ---: | --- |
| **A. Core E2E Receipt Validators, Offline/QEMU E2E Suites & Guest E2E Probes** | 54 | 25,324 | **KEEP (E2E Baseline)** |
| **B. High-Signal Host-Emulated / Isolated Tests (Unique Failure Coverage)** | 12 | 10,123 | **KEEP (Distinct Real Bugs Missed by E2E)** |
| **C. Low-Signal / Redundant Unit & Static Boilerplate Tests** | 10 | **8,931** | **CANDIDATE FOR REMOVAL (4 Parallel Batches)** |
| **TOTAL INVENTORIED** | **76** | **44,378** | **20.1% LOC reduction with zero E2E regression** |

---

## 2. Established Actual E2E Coverage Baseline

Before classifying any test as redundant, we establish the exact failure classes already proven by real End-to-End suites in `Glass7`:

| E2E Suite / Validator | Execution Environment | Exact End-to-End Coverage Proven |
| --- | --- | --- |
| `drivers/graphics/wddm/receipt.py` (529 L) + guest probes `d3dcheck.c`, `draw_verify.inc`, `g7d3d.c`, `g7d11.c`, `g7wddm.c`, `glass.c` | Real Win7 SP1 x64 boots on **QEMU TCG**, **Aurora Metal CSM (16 vCPUs)**, and **bare-metal J516c M3 Max** | `g7w11.sys` KMD + `g7umd.dll` UMD load/start, WDDM 1.1 KMT (`1105`), genuine `winsat dwm`, live DWM Aero Glass (`composition=1 opaque=0`, real red/blue glass deltas), FL 9_1 caps + 16-entry `FORMATOP` + sRGB + SM 1.x + gamma, D3D9/9Ex HWVP, SM 2.0, 2× anisotropic & linear filtering, 8-texture + depth/stencil, 137/137 native GPU triangle draws (`2,062` primitives), `[G72D]` GPU 2D/Quad/Blur8 offload (`board70`/`aero15`), `G7GFX` 5/5 scanout readback, 720 G15C desktop frames, clean AP park & SMC power release. *(External lab evidence replay scripts such as `<LAB_DIR>/records/.../replay.py` sit outside the Git tree and re-verify bare-metal J516c receipts independently.)* |
| `tools/lab/receipt.py` (552 L) + guest probes `g7work.c`, `g7input.c`, `g7report.c`, `g7pnp.c`, `G7GFX`, `G7SMC`, `G7CTL`, `G7WIFI`, `G7NET` | Real **Vista SP2 (6002)**, **Win7 SP1 (7601)**, and **Win8.1 Update (9600)** x64 boots on **J516c M3 Max** | Full boot to WinPE & installed shell, `G7.SYS` + `G7CTL.EXE` bridge live readings, `G7SMC.EXE` live SMC + trackpad block, `G7WORK.EXE` 1–16 vCPU affinity & 4,096-px GDI readback, `G7GFX.EXE` temporary mode switch + 5-point readback + restore + registry non-mutation, `G7INPUT.EXE` physical keyboard/pointer/drag/2-finger vertical scroll, `G7NET.SYS` + `G7WIFI.EXE` DHCP lease, EL1 HW-MMU shadow paging, fenced NVMe reads, Ctrl-] serial exit, and pre-guest AGX Mode 1–3 self-tests. |
| `firmware/agx/verify_combined.py` (728 L) + `firmware/agx/e2e_combined_host.c` (1,952 L) | Offline E2E (real Mesa AGX3B validators, 42/42 UAT, EDK2 AArch64 COFF compile & `lld-link`) | Combined Mode 6 (`VM_present` + `VM_render`), Mode 4 (RAM & installed), Mode 5 (triangle), dual-VM 42/42 UAT + software ASID-TLB + Peterson-locked TTBAT replace, 5 Aurora Mesa AGX3B render validators + HAL200 CDM compute decoder, 12 fault/drift/re-entrancy/powerdown injections, bit-identical repeat `prepare.py` builds, `pair.py` CLI policy rejections, and `verify_trial_receipt.py --profile combined`. |
| `tools/agx-shaders/e2e_verify.py` (909 L) + `tools/agx-shaders/e2e_host_harness.c` (1,298 L) | Offline E2E (real `tools/d3dprobe` bytecode → GLSL → SPIR-V → Mesa NIR → G15C AGX3B) | Full dynamic D3D9 SM 2.0 translation pipeline, content-addressed cache, ARM64 freestanding ABI audit, and real Mesa AGX3B stream validation across positive & negative shader pairs. |
| `firmware/agx/present/verify_{desktop,installed,xddm}.py` (240 L) + `tools/console/qualify.py` (229 L) + `firmware/agx/render/verify_trial_receipt.py` (289 L) + `firmware/nvme/trial_timing.py` (113 L) | Real Win7 SP1 x64 on **J516c M3 Max** (and QEMU/Metal controls) | Live XDDM (`G7VBE.SYS` + `G7DISP.DLL`) across 1280×800 / 1728×1117 / 1920×1080, G15C panel conversion correlation, installed `G7MON2` continuous presentation, paired USB maintenance & serial resync, DVFS + `G7TIME` scheduling receipts, and fail-closed `G7RAM1` render receipts. |
| `tools/aero/receipt.py` (148 L) + `tools/aero/{host.py,standalone.py,glass.c,*.cmd}` | Real Win7 SP1 x64 on SVGA3D/DXVK + standalone XDDM | Direct3D 9/9Ex + D3D11 WARP frame hash + live Aero glass validation. |
| `tools/winpe/verify_winpe_qemu.py` (329 L) & `tools/pebridge/verify_pebridge_qemu.py` (461 L) | Real **QEMU TCG** BIOS x64 WinPE boots | WinPE ISO El Torito boot, BCD `testsigning=1` without `nointegritychecks`, real signed `G7.SYS` kernel load & `G7CTL.EXE` verification. |
| `tools/netpackage/verify_netpackage_e2e.py` (565 L) & `tools/stage/test_e2e.py` (1,766 L) | Real OpenSSL/osslsigncode & real userspace `mkntfs` MBR+NTFS disk images | Full NT 6 CAT v1 + Authenticode signing pipeline (FM-01..FM-12) and offline NTFS staging against real dirty/corrupt/symlink/unicode disk images. |
| `tools/lab/imports.py` (81 L) & `tools/lab/matrix.py` (70 L) | Host PE import checker against real Vista SP2 / Win7 SP1 / Win8.1 x64 media | Resolves all 295 direct named imports across every shipped x64 binary against genuine Windows system DLLs from all 3 supported NT 6 editions. |

---

## 3. Complete 76-File Inventory & Classification

### 3.1 Category A — KEEP: E2E Validators, Offline/QEMU E2E Suites & Guest E2E Probes (54 Files, 25,324 LOC)

All 54 files below are either E2E receipt validators, real QEMU/disk/signing/shader E2E harnesses, or production guest/firmware probe code executed inside E2E sessions:

| File | LOC | Role in E2E Baseline |
| --- | ---: | --- |
| `drivers/graphics/wddm/receipt.py` | 529 | Primary WDDM / D3D9 / FL 9_1 / Aero / Combined / Accel2D E2E validator |
| `drivers/graphics/wddm/d3dcheck.c`, `draw_verify.inc`, `D3DCHECK.md` | 4,171 | Guest streaming D3D9/9Ex/FL9_1/Aero/Accel2D E2E probe binary |
| `tools/d3dprobe/g7d3d.c`, `tools/d3d11/g7d11.c`, `tools/wddmcheck/g7wddm.c` | 4,568 | Guest D3D9/9Ex, D3D11 WARP, and WDDM KMT E2E probe binaries |
| `tools/aero/receipt.py`, `host.py`, `standalone.py`, `glass.c`, `glass.cmd`, `trial.cmd`, `verify.cmd` | 559 | Hosted SVGA3D & standalone XDDM Aero E2E harness + receipt validator |
| `tools/lab/receipt.py`, `guard.py`, `imports.py`, `matrix.py` | 899 | On-device J516c Vista/7/8.1 E2E validator, power guard, real OS import audit, matrix |
| `tools/g7input.c`, `tools/g7pnp.c`, `tools/g7report.c`, `tools/g7work.c` | 1,645 | Guest physical input, PCI inventory, OS/bridge report, and 16-CPU/GDI E2E probes |
| `tools/console/qualify.py`, `tools/console/event_report.py` | 307 | Live QEMU/Metal COM1 & XDDM E2E driver + Windows event-log decoder |
| `drivers/graphics/vbe/qualify.cmd` | 79 | Guest XDDM 3-resolution qualification runner |
| `drivers/wifi/radiotest.{c,h}`, `drivers/wifi/traytest.{c,h}` | 1,118 | Production subcommands compiled directly into `G7WIFI.EXE` (NOT unit tests!) |
| `firmware/agx/verify_combined.py`, `firmware/agx/e2e_combined_host.c` | 2,680 | Core combined Mode 4/5/6 offline E2E verifier & dual-VM UAT harness |
| `firmware/agx/present/verify_desktop.py`, `verify_installed.py`, `verify_xddm.py`, `capture_desktop.py`, `G7PresentBench.inc` | 333 | On-device G15C desktop/installed/XDDM E2E receipt verifiers & bench correlator |
| `firmware/agx/render/verify_trial_receipt.py`, `g7_depth_probe.{c,h}` | 665 | On-device `G7RAM1` render receipt verifier & Mode 3 depth self-test compiled into `G7Agx.lib` |
| `firmware/agx/src/g7_agx_efi_link_probe.c` | 118 | Closed-link ARM64 PE32+ EFI probe invoked by `compose.py` on every real AGX build |
| `firmware/nvme/bench_seed.py`, `firmware/nvme/trial_timing.py` | 221 | RAM trial seed packager & DVFS/`G7TIME` receipt decoder |
| `tools/agx-shaders/e2e_verify.py`, `tools/agx-shaders/e2e_host_harness.c` | 2,207 | Dynamic D3D9 SM2 → Mesa AGX3B offline E2E verifier |
| `tools/winpe/verify_winpe_qemu.py`, `tools/winpe/g7peprobe.c` | 891 | Real QEMU WinPE E2E verifier & guest probe |
| `tools/pebridge/verify_pebridge_qemu.py` | 461 | Real QEMU signed `G7.SYS` WinPE E2E verifier |
| `tools/netpackage/verify_netpackage_e2e.py` | 565 | Real CAT/Authenticode signing & INF E2E verifier (FM-01..FM-12) |
| `tools/stage/test_e2e.py` | 1,766 | Real userspace `mkntfs` MBR+NTFS offline staging E2E suite |
| `tools/bootcheck/check.asm`, `tools/bootcheck/image.py` | 120 | Real BIOS 24 GiB / 4 GiB-boundary volatile IDE disk boot E2E probe |
| `tools/sign/testsign-nt6-x64.sh`, `guest/{install,uninstall}-guest-testsign.cmd` | 1,422 | Disposable guest test-signing tooling (not unit tests) |

---

### 3.2 Category B — KEEP: High-Signal Host-Emulated / Isolated Tests (12 Files, 10,123 LOC)

Every file below catches **distinct, high-severity kernel/security/hardware-safety bugs that happy-path E2E boots miss** (and in several cases *cannot* safely inject on live hardware or a real LAN):

| Files | LOC | Distinct Real Failure Classes Caught That Existing E2E Misses |
| --- | ---: | --- |
| `drivers/bridge/e2e_host_test.c` + `drivers/bridge/test_inc/{ddk/ntddk.h,ddk/ntifs.h,windows.h}` (4 files) | 2,430 | **Kernel BSOD & credential security:** (1) `PASSIVE_LEVEL` IRQL gate preventing BSOD `0x0A` (`IRQL_NOT_LESS_OR_EQUAL`); (2) `RtlSecureZeroMemory` verification proving Wi-Fi passphrases are wiped from `METHOD_BUFFERED SystemBuffer` and kernel stack on *every* success and error path; (3) OOM / wrong-chip / wrong-board admission rollback proving zero leaked devices, symlinks, or `MmMapIoSpace` mappings; (4) `GXP_CAP_GPU` fail-closed denial & non-admin ACL refusal. Happy-path `tools/lab/receipt.py` and `verify_pebridge_qemu.py` never inject OOM, high IRQL, or inspect scrubbed kernel stack bytes. |
| `drivers/wifi/e2e_host_test.c` + `drivers/wifi/test_inc/{iphlpapi.h,windows.h}` (3 files) | 1,585 | **Wi-Fi downgrade security & zero-leak privacy:** (1) Refusal of OPEN evil-twin downgrade during WPA2 recovery; (2) fail-closed block on MIC error / BSSID change; (3) APIPA `169.254.0.0/16` never misreported as `DHCP=LEASED`; (4) SSID containing `-50dBm` parsing injection; (5) Ring-3 passphrase buffer wipe and zero-leak assertion proving SSID, IP, GUID, and MAC never appear in `/status` or `/scan` output. Live DHCP E2E cannot safely stage rogue evil-twin APs or MIC attacks on a real LAN. |
| `drivers/graphics/vbe/dll/e2e_host_test.c` (1 file) | 949 | **Kernel-session XDDM rendering & bugcheck safety:** (1) 4-quadrant self-overlapping `DrvCopyBits`/`DrvBitBlt(SRCCOPY)` scroll corruption (both trivial and `DC_COMPLEX` multi-rect `CLIPOBJ`); (2) `VIDEO_MODE_NO_64_BIT_ACCESS` 32-bit-only VRAM store compliance; (3) `DrvEnableSurface` / `DrvEnablePDEV` partial-failure OOM rollback and `VideoRamBase` vs `FrameBufferBase` unmap leak (prevents Win32k bugchecks). Real XDDM E2E (`verify_xddm.py`, `qualify.py`) only verifies mode switches and 5-point static solid readback. |
| `drivers/network/verify_network.py` (1 file) | 2,207 | **NDIS 6.0 kernel DMA & PnP lifecycle bugs:** (1) S03 enforces the 32-bit PCnet DMA ceiling (`>= 4 GiB` rejected cleanly; 2 GiB guest E2E never triggers >4 GiB PA); (2) S02 rejects non-PCnet PCI IDs / bridge headers / missing IRQ; (3) S07 exercises multi-NB NBL, fragmented multi-MDL NB, and `<60B` zero-padding (prevents Ethernet runt info-leak); (4) S09/S10 exercise async `MiniportPause` (`NDIS_STATUS_PENDING` with held RX NBL) + `MiniportResetEx` + `SurpriseRemove` + zero-leak `Halt` (prevents NDIS bugcheck `0x9F`). *(Note: its duplicated 300-line static PE32+ block can optionally be trimmed once a shared PE helper exists, while keeping the S01–S11 NDIS harness intact.)* |
| `firmware/agx/verify_agx.py` + `firmware/agx/e2e_host.c` (2 files) | 1,570 | **Single-CPU Mode 1/2/3 self-test & J516c hardware safety gates:** (1) Exercises `compose.py` single-CPU Mode 1 (`boot-only`), Mode 2 (`render`), and Mode 3 (`depth` + Z32F tiled-Z bijection + Pass-2 Z-load trap); (2) tests all 10 fail-closed negative `compose.py` gates (symlinks, radio-enabled overlay, SMP overlay, forbidden SMC tokens, bad Mu export receipt, unsafe ANS storage flags); (3) tests `g7_agx_j516c_validate_resources` negative ADT/VA-hole contract failures. `verify_combined.py` only covers 16-vCPU Mode 4/5/6 and does NOT invoke `compose.py` CLI or `g7_depth_probe`. |
| `firmware/radio/verify_radio.py` (1 file) | 1,382 | **Firmware Wi-Fi isolation & DMA safety:** Verifies `GxpLeaseFrame` non-DHCP LAN packet blocking on both TX and RX, warm-reboot reset, tampered wireless firmware digest refusal, symlink rejection, and EDK2 AArch64 compilation of the BCM4388 runtime port. Happy-path live DHCP E2E cannot inject rogue non-DHCP frames or corrupted firmware blobs onto physical silicon. |

---

### 3.3 Category C — CANDIDATE FOR REMOVAL: Low-Signal / Redundant Tests (10 Files, 8,931 LOC)

Every file below is a low-signal host-mocked unit test or copy-pasted static PE header boilerplate whose failure modes are **already caught by established real E2E tests** (or only test dead unlinked code):

| File | LOC | What It Tests | Exact Proof of Redundancy (Which E2E Already Catches All Real Failures) |
| --- | ---: | --- | --- |
| `drivers/graphics/e2e_host_test.c` | 1,433 | Compiles `g7gfx.c` against a 258-line fake `windows.h` mocking `ChangeDisplaySettingsExA`, `EnumDisplaySettingsA`, `GetPixel`, `SetCursorPos`, and `GetVersionExA`. | **100% superseded by live E2E:** Real `G7GFX.EXE` executes in every `tools/lab/receipt.py --require-display` run across **Vista SP2, Win7 SP1, and Win8.1 x64**, every `drivers/graphics/wddm/receipt.py` run (QEMU, Metal CSM, J516c), `verify_xddm.py`, and `qualify.py`. Mocking Win32 GDI/CDS in C on macOS cannot catch real display-driver mode rejection, DWM window clipping, or framebuffer shear — every real `G7GFX` bug (`702caa4`, `c561199`) was caught by live Windows E2E, never by this mock. |
| `drivers/graphics/test_inc/windows.h` | 258 | Mock Win32 header used exclusively by `drivers/graphics/e2e_host_test.c`. | Dead once `drivers/graphics/e2e_host_test.c` is removed. |
| `drivers/graphics/verify_graphics.py` | 615 | Copy-pasted static PE32+ header/checksum/manifest/determinism audit of `G7GFX.EXE`. | Real PE loading, manifest version reporting, and all 295 direct imports are checked across genuine Vista SP2 / Win7 SP1 / Win8.1 x64 media by `tools/lab/imports.py` and live execution in `tools/lab/receipt.py --require-display` + `drivers/graphics/wddm/receipt.py`. |
| `drivers/smc/verify_smc.py` | 1,963 | Copy-pasted PE32+ static audit (~650 L) + embedded C string mocking `DeviceIoControl` and `Shell_NotifyIconA` for `g7smc.c` (~1,300 L). | `G7SMC.EXE` is a read-only `G9SM`/`G9TP` reader whose real x64 binary is verified on Vista SP2, Win7 SP1, and Win8.1 x64 by `tools/lab/receipt.py` (`bridge=1 smc_live=1 trackpad_block=1`), `tools/lab/imports.py`, and `tools/pebridge/verify_pebridge_qemu.py`. Synthetic temperature hysteresis and mocked tray tooltip strings do not catch real SMC/HVC/ACPI failures on J516c. |
| `drivers/bridge/verify_bridge.py` | 627 | Copy-pasted static PE32+ header/checksum/`.reloc`/`.pdata`/determinism audit of `G7.SYS` & `G7CTL.EXE`. | Real signed `G7.SYS` loading and `G7CTL.EXE` execution are verified in QEMU WinPE (`tools/pebridge/verify_pebridge_qemu.py`), on real Vista SP2 / Win7 SP1 / Win8.1 x64 hardware (`tools/lab/receipt.py`), and via `tools/lab/imports.py`. *(Optional: if Vista-specific `HIGH_ENTROPY_VA`/OSVer 6.0 CI gating is wanted without running Vista hardware on every commit, replace all 5 duplicated `verify_*.py` scripts with one ~120-line shared `tools/lab/check_pe64.py`.)* |
| `drivers/wifi/verify_wifi_x64.py` | 489 | Copy-pasted static PE32+ header/checksum/disasm/determinism audit of `G7WIFI.EXE`. | `G7WIFI.EXE` imports are checked against Vista/7/8.1 by `tools/lab/imports.py`, security/privacy logic by `drivers/wifi/e2e_host_test.c` (kept), and live runtime by `tools/lab/receipt.py --require-network`. |
| `drivers/graphics/vbe/verify_vbe.py` | 409 | Copy-pasted static PE32+ header/checksum/no-CRT audit of `G7VBE.SYS`. | `G7VBE.SYS` is linked with `-nostdlib` (any CRT symbol fails linking immediately) and verified live across 1280×800 / 1728×1117 / 1920×1080 on real Windows 7 SP1 x64 by `firmware/agx/present/verify_xddm.py` and `tools/console/qualify.py`. |
| `drivers/graphics/vbe/dll/verify_g7disp.py` | 581 | Copy-pasted static PE32+ header audit + `cross_check_mingw_abi` for `G7DISP.DLL`. | `drivers/graphics/vbe/dll/xddm_abi.h` already enforces **46 compile-time `_Static_assert`s** covering all ABI struct layouts, and `G7DISP.DLL` is verified live on Windows 7 SP1 x64 by `verify_xddm.py` and `qualify.py` plus `drivers/graphics/vbe/dll/e2e_host_test.c` (kept). |
| `firmware/agx/render/verify_render.py` | 711 | Standalone offline verifier for `firmware/agx/render/`: repeat shader compile, ARM64 COFF/EFI link probe, `e2e_render_host.c`, and synthetic `G7RAM1` receipt tests. | **~90% duplicated** by `firmware/agx/verify_combined.py` (which runs `compile_g15c_render.py` checks, Mode 5 & Mode 6 ARM64 COFF/EFI closed-link probes, EDK2 AArch64 compilation, 42/42 UAT + `agxw_g15_job` + all 5 Mesa AGX3B render validators + 12 fault injections, and `verify_trial_receipt.py`) and `firmware/agx/verify_agx.py` (which covers Mode 3 depth passes). Its only unique assertions test `g7_render_trial.c` (`[G7RTRIAL]`), which is **never compiled or linked** into any `compose.py`/`desktop.py` firmware profile! *(Before deleting, optionally copy the 2 negative `--profile triangle` synthetic receipt checks into `verify_combined.py:step_combined_receipt_tests`.)* |
| `firmware/agx/render/e2e_render_host.c` | 1,845 | Host C harness invoked solely by `firmware/agx/render/verify_render.py`. | Fully superseded by `firmware/agx/e2e_combined_host.c` (1,952 L) + `firmware/agx/e2e_host.c` (837 L) once `verify_render.py` is retired (and real J516c hardware draws are verified by `drivers/graphics/wddm/receipt.py --require-combined --require-sm2`). |

---

## 4. Parallel Fan-Out Cleanup Plan (Ready for Coordinator Approval)

Per `<WORKSPACE_ROOT>/AGENTS.md` (*"Fan test cleanup out across parallel subagents with separate file ownership"*), the 10 Category-C removals split into **4 completely disjoint parallel worker batches** with zero overlapping files:

| Parallel Worker | Strict Disjoint File Ownership | Files Removed | Companion Makefile / Doc Edits | Post-Cleanup Verification |
| --- | --- | --- | --- | --- |
| **Worker C1** (`drivers/graphics/` root) | `drivers/graphics/{e2e_host_test.c,test_inc/windows.h,verify_graphics.py,Makefile,FAILURE_MODES.md}` | `e2e_host_test.c`, `test_inc/windows.h`, `verify_graphics.py` (−2,306 LOC) | Remove `verify`/`test`/`e2e` targets from `drivers/graphics/Makefile`; update `FAILURE_MODES.md` to cite `tools/lab/receipt.py --require-display` & `drivers/graphics/wddm/receipt.py`. | `make -C Glass7 graphics-x64` |
| **Worker C2** (`drivers/smc/`) | `drivers/smc/{verify_smc.py,Makefile}` | `verify_smc.py` (−1,963 LOC) | Remove `verify`/`e2e` targets from `drivers/smc/Makefile`. | `make -C Glass7 smc-x64` |
| **Worker C3** (Duplicated PE32+ `verify_*.py` scripts) | `drivers/bridge/{verify_bridge.py,Makefile,FAILURE_MODES.md}`, `drivers/wifi/{verify_wifi_x64.py,Makefile,FAILURE_MODES.md}`, `drivers/graphics/vbe/{verify_vbe.py,Makefile,miniport.md}`, `drivers/graphics/vbe/dll/{verify_g7disp.py,Makefile,FAILURE_MODES.md}` | `verify_bridge.py`, `verify_wifi_x64.py`, `verify_vbe.py`, `verify_g7disp.py` (−2,106 LOC) | Keep `make test` (`e2e_host_test.c`) intact in `bridge`, `wifi`, and `vbe/dll`; remove redundant `verify` targets (or point them at a single shared ~120-line `tools/lab/check_pe64.py` if coordinator elects to retain offline Vista PE-header CI checks). | `make -C Glass7 drivers-x64 vbe-x64 && make -C Glass7/drivers/bridge test && make -C Glass7/drivers/wifi test && make -C Glass7/drivers/graphics/vbe/dll test` |
| **Worker C4** (`firmware/agx/render/`) | `firmware/agx/render/{verify_render.py,e2e_render_host.c,README.md,FAILURE_MODES.md}`, `firmware/agx/verify_combined.py` *(optional 2-case triangle receipt port)* | `verify_render.py`, `e2e_render_host.c` (−2,556 LOC) | Update `firmware/agx/render/README.md` to reference `firmware/agx/verify_combined.py` & `verify_agx.py`; optionally port the 2 negative `--profile triangle` synthetic receipt checks into `verify_combined.py`. *(Evaluate retiring unlinked `g7_render_trial.{c,h}` in a separate follow-up.)* | `python3 -B Glass7/firmware/agx/verify_combined.py --help && python3 -B Glass7/firmware/agx/verify_agx.py --help` |
