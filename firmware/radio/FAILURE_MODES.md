# Glass7 Opt-In Physical Wi-Fi Firmware Failure Modes (Pre-Implementation Analysis)

This document enumerates how the standalone Glass7 opt-in ARM64 physical Wi-Fi
firmware overlay composer, freestanding Broadcom BCM4388 UEFI driver stack,
`GXP1`/`G9WB` ABI wiring, virtual PCI NIC datapath, DHCP-only restriction, and
optional private one-boot join protocol can fail. Written before implementation
and offline verification per `AGENTS.md`.

Scope boundaries:
- Repo ownership: `firmware/radio/` ONLY. Parent owns `firmware/prepare.py`,
  the base offline composed overlay (`g7a/overlay`), and the verified Mu
  export (`fixpair-nt5`).
- Private output ownership: `j516c/records/glass7-20261229/radio/` ONLY.
- Zero runtime or build dependency on sibling repositories (`GlassXP`, `Glass9x`).
- Zero hardware access, zero credential/Keychain reads, zero commits/PRs.

---

## 1. Input Pinning, Path Isolation & Standalone Boundaries

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| RF-IN01 | Mutating parent's offline overlay (`g7a/overlay`), verified Mu export (`fixpair-nt5`), `AuroraSilicon`, `mu`, `wireless-j516c-stage`, or writing private outputs inside `Glass7` or any Git repo | Refuse existing/symlink `--out` or any `--out` inside `Glass7` or any input directory. Copy `--offline-overlay` read-only into a private mode-`0700` staging directory and publish atomically via rename. Verify pre/post SHA-256 of parent's `--offline-overlay` is unchanged. |
| RF-IN02 | Tampered, wrong-revision, wrong-guest, or symlink-containing Mu export (`--source`) | Authenticate `source.json` against exact pinned SHA-256 receipt (`4d28da82...`) for Mu `f7f88f02b73211e4451894990981be99b3d84dab`, `target=j516c`, `guest=nt5`, refuse any symlink/special file, and verify every file's SHA-256 digest before reading `AuroraCsm.inf`. |
| RF-IN03 | Corrupted, wrong-machine, oversized, or symlinked wireless reference firmware (`--firmware`) | Validate `manifest.json` (`J516c`, `apple,j516c`, `apple,jura`, `pci.wifi == 14e4:4434`), reject symlinks or traversal names, enforce `0 < size < 3 MiB`, verify SHA-256 for all 6 Wi-Fi roles (`firmware`, `nvram`, `signature`, `clm`, `txcap`, `calibration_msf`), append 4096 bytes of fresh CSPRNG entropy (`os.urandom`), bind exact package byte count + SHA-256 into `G9Image.h`, and cross-check `j516wifi.bin` against `G9Image.h`. |
| RF-IN04 | Composing over a non-Glass7 or already-radio-patched overlay | Verify all 5 required offline overlay files (`AuroraCsmUefiHost.c`, `AuroraCsmBios.c`, `AuroraCsmDevices.c`, `AuroraCsmMachine.h`, `Glass7Disk.inc`), require `G7Mount`, `GxpPublishBiosIdentity`, `GXP_BUILD_CAPS 0x3u`, cooling patch marker, and refuse overlays that already contain `G9Radio.inc`, `WebSend`, or `G9BootJoin`. |
| RF-IN05 | Accidental runtime or build dependency on `GlassXP` or `Glass9x` | Keep all C headers, C sources, port layer, autojoin includes, `join_transfer.py`, `compose.py`, and `verify_radio.py` self-contained under `Glass7/firmware/radio/`. Audit all checked-in files for zero references/imports of sibling `GlassXP`/`Glass9x` paths. |

---

## 2. Storage Safety, Thermal Protection & Zero-Capture Invariants

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| RF-ST01 | Internal Apple NVMe (`ANS`) accidentally enabled in Mu firmware flags | When `--mu` is supplied, evaluate pinned `Platform/Features.py` (`j516c --with csm --with wireless --without storage`) and fail closed unless all 5 ANS defines (`NTASI_ENABLE_ANS`, `NTASI_ANS_PUBLISH_ACPI`, `NTASI_ANS_DXE_BRINGUP`, `NTASI_ANS_PUBLISH_BLOCK_IO`, `NTASI_ANS_PRESERVE_FOR_OS`) resolve `FALSE`, `AURORA_CSM_ENABLE == TRUE`, and `NTASI_ENABLE_WIRELESS_DART_HANDOFF == 1`. |
| RF-ST02 | Physical/USB disk exposure or host upload/capture re-enabled | Reject `H->UsbHddBlk != NULL` in both `G7Mount` and `G9Startup`. Keep `G9Private = TRUE` unconditionally, `CaptureOff = TRUE` (never cleared), `TempSave` returning `FALSE`, zero live `TempSave()` / `TempSend()` calls, and backtick/exit uploads disabled. |
| RF-TH01 | Thermal protection or SMC fan-release regression | Preserve `// Glass9x cooling reliability patch v1`, `PollLegacyPower`, `CloseLegacyPower`, `ReleaseLegacyPowerSession`, and stepped zero-RPM floors verbatim. Ensure `CloseLegacyPower(H)` executes BEFORE `G9Shutdown()` on terminal exit and init failure. Fail closed if any forbidden SMC write token (`Ftst`, `F0Md`, `F1Md`, `F0Tg`, `F1Tg`, `smc_write`) is introduced. |

---

## 3. Glass7 Overlay & ARM64 Hardware Bring-Up Integration

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| RF-G701 | `G9Startup` falsely rejecting Glass7 HDD-only boots (`ISO_SRC_NONE`) | In Glass7, `Glass7Disk.inc` opens `glass7.hdd` into `G7Source` and leaves `H->Iso.Kind == ISO_SRC_NONE` when `glass7.iso` is absent. Update `G9Startup` to require `H->NumVcpus == 1 && H->UsbHddBlk == NULL && H->AuraXferBase != 0ULL && (H->Iso.Kind == ISO_SRC_NONE || H->Iso.Kind == ISO_SRC_HV_XFER) && G9Board()` so both HDD-only and ISO boots succeed while UEFI-file/NTFS physical-disk ISOs remain blocked. |
| RF-G702 | Stage-1 GCD or TTBR0 MMIO guard faulting BCM4388 PCIe/DART (`0x580000000..0x600000000`) or `H->AuraXferBase` | Skip `[0x580000000..0x600000000)` whenever `G9Pci` is TRUE (in both GCD and TTBR0 guard loops), and preserve `H->AuraXferBase` in both loops so HDD-only `G7Source` and live Wi-Fi MMIO/DART never take EL1 Data Aborts during `CsmMachineRun`. |
| RF-G703 | Hardware/DART safety regression (untranslated DMA, premature BusMaster, page-free on failed DART unmap, Bluetooth disturbance) | Enforce exact J516c ADT (`chip-id 0x6031`, `board-id 0x46`, `apcie0 0x580000000`, `dart-apcie0 0x594000000`), verified `NTASI_WIRELESS_DART_RESERVATION_HOB` v2, empty L1/L2 slots, native BAR size probe, Bluetooth `14e4:5f72` left quiescent, `g9_master()` blocked until `G9Dma == TRUE`, OTP identity binding, `BCryptGenRandom` fail-closed on `g9_random != 1`, and intentional page leak if `g9_dma_unmap()` fails to confirm PTE retraction + TLB flush. |
| RF-G704 | Stale in-flight `G9WB` / DHCP state surviving a guest warm reboot (`RestartGuest:`) | Reset `mG9w` inside `CsmDevicesInit()`, call `G9ResetGuest()` before `CsmMachineInit` on warm reboot (`RestartCount > 0`) to clear `G9Pending`, volatile-wipe `G9Cmd`, and clear `GxpLease`/`GxpXid`/`GxpDhcpSent`/`GxpAwaitSource` without tearing down the live radio. Also wipe `GxpLease`/`GxpXid`/`G9Cmd` in `G9Shutdown()`. |

---

## 4. `GXP1` / `G9WB` BIOS ABI & NIC Datapath Matching `G7NET`

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| RF-AB01 | `G7.SYS` bridge refusing Wi-Fi due to missing `GXP_CAP_WIFI` or `0xFD070` magic, or false GPU advertisement | Set `GXP_BUILD_CAPS = 0x7u` (`SMC | TRACKPAD | WIFI`, keeping `GXP_CAP_GPU == 0`), wire `GxpWifiCapabilityLive(M)` to `(M->Host.WebSend != NULL) && (M->Host.WebPoll != NULL) && G9Ready`, and write `0x42573947u` (`"G9WB"`) to `M->BiosRom + 0xD070` in `CsmBiosInit` when `WebSend && WebPoll` are present. Verify `G9WB` I/O ports `0x5040..0x504C` emit exact 6432-byte replies matching `drivers/bridge/wifi_abi.h` and `wifi_kernel.c`. |
| RF-AB02 | Fallback to host UEFI SNP or PXE when onboard radio fails to start (`!G9Ready`) | Always clear `Ops.Net`, set `Ops.DisableNic = 1u; Ops.DisablePxe = 1u;` before checking `if (G9Ready)`. Only enable the virtual PCI NIC and bind `G9Tx`/`G9Rx`/`G9Link`/`G9Mac` when `G9Ready == TRUE`, always keeping `Ops.DisablePxe = 1u`. |
| RF-AB03 | NIC personality mismatch with Windows NT 6.x x64 / `G7NET` or ACPI IRQ rerouting on `e1000` | Compile `-DAURORA_CSM_ENABLE_PCNET` into `AuroraCsm.inf` and support explicit `--nic e1000` (default: Intel 82540EM `8086:100E`, `SUBSYS_001E8086`, `REV_03`, **for guest inbox drivers only** such as Vista/7/8.1 x64 inbox `e1g6032e.sys`; binding `G7NET` is NOT required) and `--nic pcnet` (AMD PCnet-PCI `1022:2000`, `SUBSYS_20001022`, `REV_02`, **for `G7NET`**, which is PCnet-only and required on x64 NT6 because Windows Vista/7/8.1 x64 have no inbox PCnet driver). Update `M->E1000.Irq` on PCI `0x3C` writes in `AuroraCsmDevices.c` (mirroring `CsmPcnetSetIrqLine`) because DSDT `LNKB` permits IRQ 10 or 11. |

---

## 5. Live Scan, Optional Private Boot Join & DHCP-Only Restriction

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| RF-NW01 | Non-DHCP guest traffic escaping onto the LAN or arbitrary LAN traffic entering the guest | Enforce `GxpLeaseFrame` unconditionally on BOTH `G9Tx` and `G9Rx` (identical to GlassXP `lab_join`): allow ONLY unfragmented IPv4 UDP BOOTP/DHCP frames (`68->67` TX `BOOTREQUEST`, `67->68` RX `BOOTREPLY` with matching `Radio.mac`, DHCP cookie `99.130.83.99`, exact IP/UDP/frame lengths, and matching active `GxpXid` on RX). Zero RX scratch buffer on dropped non-DHCP frames. Detect and block the guest's first post-DHCPACK IPv4 frame using `GxpLease` with `[GXP] Guest used leased IPv4 source (blocked)` and wipe `GxpLease`. |
| RF-NW02 | Unintended preboot credential transfer when `--boot-join` is NOT selected | Omit `g9join.buf` Tag 5 mapping, `boot.inc`, `target.inc`, and `G9BootJoin(H)` completely from the composed overlay unless `--boot-join` is explicitly passed. |
| RF-NW03 | Preboot join leaking secrets/PMK/SSID/IP/MAC or matching an OPEN evil twin | When `--boot-join` is enabled: read 80-byte `g9join.buf` (`G9W1`...`G9W1-END`) once on Tag 5 immediately after `j516wifi.bin` Tag 4 closes, volatile-wipe `file.XferWin` + cache-clean immediately, match exact raw SSID bytes AND `G9_SEC_WPA2` in `g9_boot_target()` (rejecting OPEN/WPA3/substring matches), volatile-wipe `profile`, `hex`, `gen`, `msg`, `rows`, and log only fixed markers (`[G9BOOT] link=%u before guest`, `[G9BOOT] DHCPACK for onboard adapter`). |
| RF-NW04 | Guest disrupting a preboot Keychain association via `G9WB` `OP_JOIN`/`OP_DISCONNECT` | Automatically force `G7_RADIO_READONLY_CONTROL=1` whenever `--boot-join` is enabled (and optionally via `--readonly-control`), allowing only `OP_SCAN (4)` and `OP_STATUS (6)` from the guest while rejecting `OP_JOIN (5)` and `OP_DISCONNECT (7)` with `[GXP] lab control denied`. |
| RF-NW05 | Stale/leaked secrets in `G9WebIo.h` or `g9_control.c` or WPA2->OPEN downgrade | Wipe `mG9w.req` with volatile writes on every submit/abort; wipe `pmk` and `g_join_scratch` via `g9_secure_zero`; refuse OPEN join when privacy bit is set or passphrase is non-empty; fail closed on autonomous `ROAM` or repeated `MIC_ERROR`; require `PSK_SUP` completion (`WLC_SUP_KEYED`) before reporting `g9_control_link() == 1`. |

| RF-NW06 | Host `boot_join.py` launching with wrong firmware digest, enabled ANS storage, non-zero `g9join.buf` placeholder, world-readable helper, or tampered `join_transfer.py` | Pin `join_transfer.py` SHA-256 inside `boot_join.py`; validate `glass7.firmware.radio.v1`, 5 ANS defines `FALSE`, `NTASI_ENABLE_WIRELESS_DART_HANDOFF=1`, `boot_join=True`, `readonly_control=True`, `dhcp_only_datapath=True`, `uploads_enabled=False`, `captures_enabled=False`, 80 zero bytes in `serve/g9join.buf`, exact `j516wifi.bin` SHA-256, and strict owner-only mode on the operator-supplied helper; set `RLIMIT_CORE=0`. |

---

## 6. Offline Compilation & Behavioral Verification

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| RF-BD01 | AArch64 COFF compilation errors, MSVC pooled string COMDAT (`??_C@_*`) false duplicate errors, stack-probe `__chkstk`, real duplicate symbols, or missing links against Mu EDK2 headers (including `g7d/overlay` JIT + `AuroraCsmCpu.c` diagnostic CPUID marker) | Compile `port/` (`AppleBcmWifi*.c`, `g9_bcm_runtime.c`, `g9_libc_compat.c`), `adapter.c`, and `g9_control.c` with `clang --target=aarch64-windows-msvc -ffreestanding -fno-stack-protector -mno-stack-arg-probe`, archive `G9Wifi.lib` with `llvm-ar`, merge only COFF read-only string COMDATs (`R` + `??_C@_*`) while failing closed on any real duplicate symbol, AND compile composed `AuroraCsmUefiHost.c`, `AuroraCsmDevices.c`, `AuroraCsmBios.c`, `AuroraCsmCpu.c`, and `AuroraCsmCore.c` with AArch64 EDK2 CLANGPDB flags against real Mu headers (`-Wall -Werror`), verifying zero unresolved `g9_*` symbols and zero `__chkstk` probes. |
| RF-BD02 | Behavioral bugs in `G9WebIo.h`, `g9_control.c`, `target.inc`, `GxpLeaseFrame`, `G9LeaseEvent`, or `compose.py` missed by compile-only checks | Run host-compiled E2E behavioral harness exercising the real C sources (PBKDF2 test vector, escan parse/dedup/rank, WPA2/OPEN join gating, `g9_boot_target` raw SSID matching, `G9WB` port protocol + scrubbing, DHCP TX/RX allow/deny + leased-IP block + zero-PII logging, read-only control gate) plus negative/positive `compose.py` tests, emitting a repeatable JSON verification artifact. |
