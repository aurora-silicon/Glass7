# Glass7 Opt-In ARM64 Physical Wi-Fi Firmware (`firmware/radio`)

Standalone opt-in physical Wi-Fi firmware composition layer and one-boot join
helpers for **Glass7** (Windows Vista / 7 / 8.1 x64 under Mu `AuroraCsm` on
**Apple M3 Max J516c**, Broadcom BCM4388 `14e4:4434`).

Ported from MIT Aurora GlassXP radio, services, autojoin, and NIC logic with
**zero** runtime or build dependency on sibling repositories (`GlassXP` or
`Glass9x`). Parent owns `firmware/prepare.py`, the offline composed overlay
(e.g. `build/g7d/overlay` with JIT enabled and `AuroraCsmCpu.c` diagnostic CPUID
markers, or `--interpreter` overlays such as `build/g7a/overlay`), Mu `.fd`
sealing, and hardware deployment. This component applies an explicit opt-in
radio layer onto a **new private copy** of that offline overlay without touching
parent's files.

---

## NIC Personality & Whether Binding `G7NET` Is Required

| `--nic` | Virtual PCI Device (`00:03.0`) | Guest Driver Binding | Is Binding `G7NET` Required? |
| --- | --- | --- | --- |
| `--nic e1000` *(default)* | Intel 82540EM PRO/1000 MT (`PCI\VEN_8086&DEV_100E`, `SUBSYS_001E8086`, `REV_03`, `Ops.UsePcnet = 2u`, 64-bit DMA) | **Guest inbox drivers only** (Windows Vista SP2 / 7 SP1 / 8.1 x64 inbox Intel PRO/1000 MT `e1g6032e.sys`). Includes dynamic PCI `0x3C` IRQ sync for `M->E1000.Irq` (`LNKB` permits IRQ 10 or 11). | **No.** `G7NET` is PCnet-only and does not bind `8086:100E`. Use `--nic e1000` when testing DHCP/radio with inbox Windows x64 NIC drivers. |
| `--nic pcnet` | AMD PCnet-PCI Am79C970 (`PCI\VEN_1022&DEV_2000`, `SUBSYS_20001022`, `REV_02`, `Ops.UsePcnet = 1u`, 32-bit DMA within Glass7's `<= 2048 MiB` RAM) | **Glass7 `G7NET` (`g7net.sys`) PCnet miniport driver.** Windows Vista/7/8.1 x64 ship no inbox AMD PCnet driver. | **Yes.** Binding `G7NET` (`g7net.sys`) on the guest is required for DHCP/packet datapath when `--nic pcnet` is selected. |

Both NIC personalities attach exclusively to `G9Tx`/`G9Rx`/`G9Link`/`G9Mac`
when `G9Ready == TRUE` and always keep `Ops.DisablePxe = 1u`. If `!G9Ready`,
`Ops.Net` is zeroed and `Ops.DisableNic = 1u` (no fallback to host UEFI SNP or
PXE).

---

## Architecture & ABI Contract

| Surface | Address / Contract | Notes |
| --- | --- | --- |
| `GXP1` BIOS Identity | `M->BiosRom + 0xD080` (`GPA 0x000FD080`) | `GXP_BUILD_CAPS = 0x7u` (`SMC \| TRACKPAD \| WIFI`; `GXP_CAP_GPU` stays `0`). Bit `GXP_CAP_WIFI (0x4)` is published **only** when `M->Host.WebSend && M->Host.WebPoll && G9Ready` on verified J516c (`chip=0x6031`, `board=0x46`). |
| `G9WB` BIOS Magic | `M->BiosRom + 0xD070` (`GPA 0x000FD070`) | Written `0x42573947u` (`"G9WB"`) when `WebSend && WebPoll` are active; checked by `G7.SYS` (`drivers/bridge/bridge.c`). |
| `G9WB` I/O Ports | `0x5040..0x504C` (32-bit `in`/`out`) | Exact 6432-byte reply wire protocol matching `drivers/bridge/wifi_abi.h` and `drivers/bridge/wifi_kernel.c` (`OP_SCAN=4`, `OP_JOIN=5`, `OP_STATUS=6`, `OP_DISCONNECT=7`). Request buffer is volatile-scrubbed on submit, abort, and guest warm reboot (`G9wReset()`). |
| Hardware Wi-Fi Stack | `G9Wifi.lib` + `j516wifi.bin` (HvXfer Tag `4`) | Freestanding AArch64 COFF build of MIT `AuroraSilicon` `AppleBcmWifi{Core,Hardware,ScanCore,SignedBoot}` + `g9_control.c` + `adapter.c`. Verifies DART handoff HOB v2, OTP identity, signed-boot SHA-256, CLM, TXCAP, calibration, and leaves Bluetooth (`14e4:5f72`) quiescent. |
| Optional Private Boot Join | `g9join.buf` (HvXfer Tag `5`, 80 bytes `G9W1..G9W1-END`) | Compiled in **only** when `--boot-join` is explicitly passed. Delivered once before `CsmMachineInit` via `firmware/radio/boot_join.py` + `firmware/radio/join_transfer.py`; `XferWin` + all local buffers volatile-wiped immediately; matched strictly against exact raw SSID bytes with `G9_SEC_WPA2`. |
| Parent `prepare.py` Support | JIT (`TRUE`/`FALSE`) + `AuroraCsmCpu.c` | Preserves parent's `AuroraCsmCpu.c` (diagnostic CPUID markers) byte-for-byte and preserves parent's JIT setting (`TRUE` in `build/g7d/overlay`, `FALSE` in `--interpreter` overlays such as `build/g7a/overlay`). |

---

## Safety, Privacy & Policy Invariants

1. **Unconditional DHCP-Only Ethernet Datapath**: `GxpLeaseFrame` is always
   enforced on both `G9Tx` and `G9Rx` (identical to GlassXP `lab_join`): only
   unfragmented IPv4 UDP BOOTP/DHCP frames (`68->67` TX, `67->68` RX) matching
   `Radio.mac`, DHCP cookie `99.130.83.99`, exact IP/UDP/frame lengths, and
   active `GxpXid` pass. Non-DHCP RX buffers are volatile-wiped on drop. Upon
   `DHCPACK`, `[G9BOOT] DHCPACK for onboard adapter` is logged once (zero IP or
   MAC logged); the first post-lease non-DHCP guest IPv4 frame using that source
   address logs `[GXP] Guest used leased IPv4 source (blocked)`, scrubs the
   in-memory IP copy, and drops the frame.
2. **Guest `G9WB` Control Policy**:
   - With `--boot-join` (or explicit `--readonly-control`): sets
     `G7_RADIO_READONLY_CONTROL=1`, permitting only `OP_SCAN (4)` and
     `OP_STATUS (6)` from the guest while rejecting `OP_JOIN (5)` and
     `OP_DISCONNECT (7)` with `[GXP] lab control denied` (matches `G7WIFI.EXE
     /status`, `/scan`, `/radiotest`).
   - Without `--boot-join` and without `--readonly-control`: allows guest
     `G9WB` `4..7` for interactive `G7WIFI.EXE` scan + join while keeping the
     Ethernet datapath strictly DHCP-only.
3. **Zero Captures, Exports, or Persistence**: `G9Private = TRUE` permanently,
   `CaptureOff = TRUE` permanently, `TempSave` returns `FALSE`, zero live
   `TempSave()`/`TempSend()` calls.
4. **Storage Safety**: All 5 Mu ANS internal NVMe storage defines audited
   `FALSE` when `--mu` is supplied (`j516c --with csm --with wireless --without
   storage`). Both `G7Mount` and `G9Startup` reject `H->UsbHddBlk != NULL` and
   non-HvXfer ISOs. `G9Startup` accepts both `ISO_SRC_NONE` (Glass7 raw
   `glass7.hdd`-only boot) and `ISO_SRC_HV_XFER`.
5. **Thermal & Cooling Protection**: Preserves `// Glass9x cooling reliability
   patch v1`, `PollLegacyPower`, `CloseLegacyPower`, `ReleaseLegacyPowerSession`,
   stepped zero-RPM delays, and zero forbidden SMC write tokens. Ensures
   `CloseLegacyPower(H)` runs before `G9Shutdown()` on terminal exit and init
   failure.
6. **Stage-1 MMIO & Warm-Reboot Hygiene**: Both GCD and TTBR0 Stage-1 MMIO
   guard loops skip `[0x580000000..0x600000000)` whenever `G9Pci` is active and
   preserve `H->AuraXferBase`. Warm reboots (`RestartGuest:`) call
   `G9ResetGuest()` and `G9wReset()` to scrub pending guest command/DHCP state
   without tearing down the live radio.

---

## CLI Usage

Choose a **fresh private output directory** outside `Glass7`, `mu`,
`AuroraSilicon`, and all input directories.

### 1. Radio-Only Live Scan + Private One-Boot Join + DHCP (Guest Inbox `e1000`, `G7NET` NOT Required)

```sh
python3.12 -B firmware/radio/compose.py \
  --source "$(cat /path/to/work)/fixpair-nt5" \
  --offline-overlay /path/to/build/g7d/overlay \
  --glass /path/to/AuroraSilicon \
  --firmware /path/to/wireless-j516c-stage \
  --mu /path/to/mu \
  --nic e1000 \
  --boot-join \
  --out /path/to/private/radio-e1000-bootjoin
```

After parent seals the Mu `.fd` with `--with csm --with wireless --without storage`,
stages `overlay.json` (copy of `<out>/manifest.json`), `serve/j516wifi.bin`, and
an 80-byte zero placeholder `serve/g9join.buf`, parent invokes our standalone
the one-shot `boot_join.py` wrapper. Generate the private run folder with [session.py](../../tools/lab/session.py) and its `--radio` option. It contains one immutable ISO or HDD, a read-only zero placeholder, the trackpad and radio packages and their digests in `inputs.json`. Each attempt consumes its run directory. Use a fresh one for a subsequent boot.


```sh
python3.12 -B firmware/radio/boot_join.py \
  /path/to/owner-only-keychain-helper \
  <sealed_mu_fd_sha256> \
  /path/to/aura-launcher.py \
  --profile /path/to/run/profile.json \
  --device "$AURADEVICE" \
  --guest-serial-device "${AURADEVICE%?}3" \
  --out /path/to/run/boot \
  boot
```

### 2. Radio-Only Live Scan + Private One-Boot Join + DHCP (`G7NET` PCnet Mode, `G7NET` Required)

```sh
python3.12 -B firmware/radio/compose.py \
  --source "$(cat /path/to/work)/fixpair-nt5" \
  --offline-overlay /path/to/build/g7d/overlay \
  --glass /path/to/AuroraSilicon \
  --firmware /path/to/wireless-j516c-stage \
  --mu /path/to/mu \
  --nic pcnet \
  --boot-join \
  --out /path/to/private/radio-pcnet-bootjoin
```

### 3. Radio-Only Live Scan + Interactive Guest Join (`G7WIFI.EXE`) + DHCP-Only (No Preboot Join)

```sh
# Inbox e1000 (G7NET not required) or swap to --nic pcnet (requires G7NET):
python3.12 -B firmware/radio/compose.py \
  --source "$(cat /path/to/work)/fixpair-nt5" \
  --offline-overlay /path/to/build/g7d/overlay \
  --glass /path/to/AuroraSilicon \
  --firmware /path/to/wireless-j516c-stage \
  --mu /path/to/mu \
  --nic e1000 \
  --out /path/to/private/radio-e1000-interactive
```

### 4. Radio-Only Live Scan + Readonly Guest Status (No Preboot Join, No Guest Join/Disconnect)

Add `--readonly-control` (without `--boot-join`): firmware executes the initial
live scan (`[G9WIFI] first radio scan response=... rows=...`) and allows guest
`G7WIFI.EXE /status` and `/scan` while denying guest `OP_JOIN` and
`OP_DISCONNECT`.

### `compose.py` Options

| Flag | Required | Description |
| --- | --- | --- |
| `--source PATH` | Yes | Verified pinned Mu `nt5` export (`fixpair-nt5`, read-only). |
| `--offline-overlay PATH` | Yes | Existing Glass7 offline overlay (`build/g7d/overlay` or `build/g7a/overlay`, read-only). |
| `--glass PATH` | Yes | Read-only `AuroraSilicon` checkout containing `drivers/AppleBcmWifi`. |
| `--firmware PATH` | Yes | Read-only private J516c reference firmware directory (`wireless-j516c-stage`). |
| `--out PATH` | Yes | Fresh private output directory (must not exist; must be outside all repos/inputs). |
| `--mu PATH` | No | Public Mu repository used to audit all 5 ANS storage defines `FALSE` at pinned revision. |
| `--nic {e1000,pcnet}` | No | Virtual PCI NIC at `00:03.0`: `e1000` (default, inbox drivers only) or `pcnet` (requires `G7NET`). |
| `--boot-join` | No | Enable private one-boot in-memory `g9join.buf` Tag 5 join and enforce readonly guest `G9WB`. |
| `--readonly-control` | No | Enforce readonly guest `G9WB` (`OP_SCAN`/`OP_STATUS` only) even without `--boot-join`. |
| `--keep-intermediate` | No | Keep intermediate `work/` (`port/` and `.obj` files) inside `--out`. |

### Outputs Produced Inside `--out`

- `overlay/`: Complete standalone Mu `AuroraCsm` radio overlay (`AuroraCsm.inf`,
  `AuroraCsm{Bios,Devices,UefiHost}.c`, `AuroraCsmMachine.h`, `Glass7Disk.inc`,
  preserved `AuroraCsmCpu.c` if present in input overlay, `G9Wifi.lib`,
  `G9Radio.inc`, `G9WebIo.h`, `G9Lease.inc`, `G9Image.h`, `radio.h`, plus
  `G9BootJoin.inc` iff `--boot-join`).
- `j516wifi.bin`: Integrity-checked BCM4388 firmware + 4096-byte CSPRNG entropy
  package matching `overlay/G9Image.h` (`G9_IMAGE_BYTES`, `G9_IMAGE_SHA`).
- `manifest.json`: Privacy-safe composition receipt (digests, NIC, `g7net_required`,
  `jit_enabled`, `has_overlay_cpu_c`, storage audit, symbol summary). Copy to
  `<run>/overlay.json` when invoking `boot_join.py`.
- `evidence.sha256`: SHA-256 checksums for `j516wifi.bin` and every file in
  `overlay/`.

---

## Offline Verification (`verify_radio.py`)

```sh
python3.12 -B firmware/radio/verify_radio.py \
  --source "$(cat /path/to/work)/fixpair-nt5" \
  --offline-overlay /path/to/build/g7d/overlay \
  --glass /path/to/AuroraSilicon \
  --firmware /path/to/wireless-j516c-stage \
  --mu /path/to/mu \
  --out-root /path/to/private/radio \
  --report /path/to/private/radio/verify-report.json
```

Environment overrides if Homebrew LLVM is in a non-default location:
`CLANG`, `LLVM_AR`, `LLVM_NM`, `LLVM_OBJDUMP`.

---

## Limitations & Qualification Scope

- **Verified offline here**:
  - Standalone `Glass7/firmware/radio/` build with zero sibling `GlassXP` or
    `Glass9x` dependencies.
  - Fail-closed `compose.py` input/output/digest/symlink/repatch guards and
    `boot_join.py` preflight policy/digest checks.
  - Full AArch64 COFF compilation of `G9Wifi.lib` (all 8 objects, handling
    MSVC pooled string COMDATs `??_C@_*` while failing closed on real duplicate
    symbols) and of the composed `AuroraCsmUefiHost.c`, `AuroraCsmDevices.c`,
    `AuroraCsmBios.c`, `AuroraCsmCpu.c` (from `build/g7d/overlay`), and
    `AuroraCsmCore.c` against real Mu EDK2 headers (`-Wall -Werror`), confirming
    zero unresolved `g9_*` / `AppleBcm*` symbols and zero `__chkstk` probes.
  - Host-compiled behavioral E2E verification of `G9WebIo.h`, `g9_control.c`,
    `autojoin/target.inc`, IEEE 802.11i PBKDF2-HMAC-SHA1, WPA2 `PSK_SUP` gating,
    `ROAM` fail-closed drop, `GxpLeaseFrame` DHCP-only TX/RX filter, RX drop
    buffer wiping, `DHCPACK` detection, leased-IPv4-source blocking, and
    readonly guest `G9WB` control enforcement.
- **Outside the offline verifier**:
  - Full Mu firmware `.fd` sealing (`Tools/mu-build j516c --with csm --with
    wireless --without storage`) and deployment.
  - Live J516c BCM4388 PCIe/DART bring-up, OTP check, signed boot, live RF scan,
    and one-boot `g9join.buf` Keychain handoff.
  - Live Windows Vista / 7 / 8.1 x64 guest testing with `G7.SYS`,
    `G7WIFI.EXE`, and inbox `e1g6032e.sys` (`--nic e1000`) or `G7NET.SYS`
    (`--nic pcnet`) confirming DHCP lease assignment and blocked post-lease
    traffic.
  - Note on `e1000` link-status transitions: `AuroraCsmNetPxe.c` checks live
    `NetLinkUp` on `E1000_REG_STATUS` and PHY register reads (`MDIC`) rather
    than raising an unsolicited `LSC` interrupt when `G9Link()` changes after
    boot. Pre-guest `--boot-join` brings link up before `CsmE1000Init`; in
    interactive (non-`--boot-join`) runs, the guest inbox NIC driver detects
    post-join link-up on its periodic link-status poll (`CheckForHang`).
  - General non-DHCP network traffic is intentionally blocked by design
    (`GxpLeaseFrame` DHCP-only restriction).

See [the hardware tests](../../docs/j516c.md) for the session recipe and [the J516c record](../../docs/hardware.md) for results. PCnet additionally applies `pcnet-diagnostics.patch` for five fixed driver results, constrained to recognized user-mode NT 6 build numbers. The verifier reverses this patch in a scratch copy and checks that the rest of the CPU implementation remains byte-identical.
