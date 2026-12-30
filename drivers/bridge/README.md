# Glass7 AMD64 NT 6.0-6.3 Kernel Bridge (`G7.SYS` & `G7CTL.EXE`)

Native AMD64 demand-start kernel bridge for Windows Vista (NT 6.0), Windows 7
(NT 6.1), and Windows 8.1 (NT 6.3) x64 Workstation guests
running under AuroraCsm on Apple silicon (**M3 Max / J516c**).

Adapted from GlassXP (Acelogic) with zero build or runtime dependency on
GlassXP or Glass9x.

## Scope & Security Contract

- **Device**: `\\.\Glass7` (`\Device\Glass7` / `\DosDevices\Glass7`)
- **Service**: `G7` (`SERVICE_KERNEL_DRIVER`, `SERVICE_DEMAND_START`, binary `System32\drivers\G7.SYS`, display name `"Glass7 NT6 firmware bridge"`)
- **Hardware admission**: Requires the real AuroraCsm BIOS banner (`"Aurora CSM Legacy BIOS v1.0"` at physical `0x000FE000`) and a checksum-valid `GXP1` descriptor at `0x000FD080` matching J516c (`chip == 0x6031`, `board == 0x46`).
- **OS admission**: `DriverEntry` calls `RtlGetVersion` and admits only NT 6.0 (`6000..6999`), 6.1 (`7600..7999`), 6.2 (`9200..9599`), and 6.3 (`9600..9999`) with `VER_NT_WORKSTATION`. Rejects NT 5.x, NT 10+, and Windows Server editions fail-closed (`STATUS_NOT_SUPPORTED`) before mapping I/O space.
- **Access control**: `FILE_DEVICE_SECURE_OPEN` plus `IRP_MJ_CREATE` rejecting non-empty `FileName`, `RelatedFileObject != NULL`, and non-elevated callers (`SeTokenIsAdmin`, which enforces UAC elevation on Vista-8.1 and rejects split-token non-elevated administrators).
- **No raw hardware access**: Zero user-selected ports, zero guest pointers, zero physical memory mappings exposed to Ring 3, zero arbitrary code paths. All IOCTLs are fixed-size 32-bit `METHOD_BUFFERED` records.
- **Tight scope (no graphics)**: Zero graphics headers or GPU kernel backends are linked into `G7.SYS`. `identify()` masks off `GXP_CAP_GPU` from `GXP_INFO.capabilities`, and `GXP_IOCTL_GPU` always scrubs input and returns `STATUS_NOT_SUPPORTED`.
- **Read-only SMC**: `GXP_IOCTL_SMC` uses `GXP_READ(0x800)` and bounded 8-retry seqlock validation (`G9SM` at `0x000FD000`), never writing to ROM or SMC hardware. Firmware retains exclusive ownership of clocks, fans, and thermal control.
- **Credential clearing**: `GXP_IOCTL_WIFI` (`G9WB` at `0x000FD070` and Ring-0 ports `0x5040..0x504C`) wipes passphrase bytes from `SystemBuffer` and kernel stack on every success and failure path (including `STATUS_NOT_SUPPORTED` and `STATUS_SHARING_VIOLATION`).
- **Safe release**: Independent exclusive owners (`b->wifi`, `b->panel`) are claimed only on `NT_SUCCESS`, released independently in `IRP_MJ_CLEANUP`, and both `GxpWifiClose()` and `GxpPanelClose()` execute on `DriverUnload`.

## Peer ABI Headers

| Header | Consumers | Purpose |
| --- | --- | --- |
| [`../../include/gxp.h`](../../include/gxp.h) | SMC, input, Wi-Fi, panel, `G7CTL.EXE` | Shared `GXP_PATH` (`\\.\Glass7`), `GXP_IOCTL_*`, `GXP_CAP_*`, `GXP_INFO` |
| [`../../include/gxp_boards.h`](../../include/gxp_boards.h) | Bridge, panel, controller | J516c (`0x6031` / `0x46`) admission predicates |
| [`../../include/gxp_os.h`](../../include/gxp_os.h) | User-mode tools & clients | Freestanding NT 6.0-6.3 AMD64 detection (`ntdll!RtlGetVersion` first, `GetVersionExA` fallback) |
| [`wifi_abi.h`](wifi_abi.h) | `wifi_kernel.c`, peer `drivers/wifi` clients | Typed `GXP_IOCTL_WIFI` `G9WB` request/reply wire ABI |
| [`panel_abi.h`](panel_abi.h) | `panel_kernel.c`, panel clients | Typed `GXP_IOCTL_PANEL_STATUS` / `GXP_IOCTL_PANEL_STEP` `DXP1` wire ABI |

## Building and Host Verification

Build both PE32+ AMD64 binaries (`build/x64/G7.SYS` and `build/x64/G7CTL.EXE`):

```sh
make -C drivers/bridge
```

Run PE32+ / import / disassembly / determinism verification and host-emulated
end-to-end verification (exercising verbatim `bridge.c`, `wifi_kernel.c`,
`panel_kernel.c`, and `ctl.c`):

```sh
make -C drivers/bridge e2e
```

Clean only bridge-owned build artifacts (leaves peer files in `build/x64/` intact):

```sh
make -C drivers/bridge clean
```

## Service Installation and Diagnostics (NT 6.0-6.3 x64)

> **Signing note**: Windows Vista/7/8.1 x64 enforce Kernel-Mode Code Signing
> (KMCS). `G7.SYS` is built unsigned here; code signing is handled externally
> by the parent build/release workflow. Never bypass OS signing enforcement.

Copy properly signed `G7.SYS` alongside `G7CTL.EXE` to a disposable NT 6.0-6.3
x64 guest and run from an **elevated Administrator** Command Prompt:

```bat
G7CTL.EXE status
G7CTL.EXE probe
G7CTL.EXE start
G7CTL.EXE stop
```

### Subcommands & Exit Codes

| Command | Behavior | Exit codes |
| --- | --- | --- |
| `G7CTL status` | Read-only check of `\\.\Glass7` (`GXP_IOCTL_INFO`) and read-only SCM query of service `G7` (`service=*`, `service_match=*`). Never modifies files or services. | `0` ready, `1` unavailable/invalid/unsupported OS |
| `G7CTL probe` | Copies `G7.SYS` to `System32\drivers\G7.SYS` (fail if exists), creates demand-start service `G7`, starts it, verifies `GXP_IOCTL_INFO`, then stops/deletes `G7` and removes `G7.SYS`. | `0` pass + clean removal, `3` explicit missing-hardware refusal (`ERROR_BAD_UNIT`/`ERROR_NO_SUCH_DEVICE`) + clean removal, `1` other error or cleanup failure |
| `G7CTL start` | Same verified install/start as `probe`, leaving service `G7` running on success and rolling back completely on any failure. | `0` running + verified, `1` error |
| `G7CTL stop` | Verifies service `G7` metadata and byte-for-byte identity of `System32\drivers\G7.SYS` against the staged `G7.SYS`, then stops/deletes `G7` and deletes `System32\drivers\G7.SYS`. Refuses to touch foreign services or mismatched files. | `0` removed cleanly, `1` error/refused |

### Diagnostic Tokens & Troubleshooting

`G7CTL.EXE` emits privacy-safe `key=value` ASCII lines with zero local paths,
hostnames, user names, or secrets:

| Output / Error Code | Meaning on NT 6.0-6.3 x64 | Diagnostic Action |
| --- | --- | --- |
| `unsupported OS` | Guest is not NT 6.0-6.3 AMD64 Workstation (e.g., NT 5.x, Windows 10/11, Server 2008/2012, or non-AMD64). | Verify OS version with `winver` / `systeminfo`; Glass7 targets Vista-8.1 x64 Workstation only. |
| `driver=missing` / `driver=arch-mismatch` | Staged `G7.SYS` not found beside `G7CTL.EXE` (or in `X64\`/`AMD64\`), or header is not PE32+ AMD64 `native:6.0`. | Confirm the exact signed `build/x64/G7.SYS` sits beside `G7CTL.EXE`. |
| `error=5` + `hint=elevate-administrator` | Caller lacks an elevated Administrator token (UAC split token or standard user). | Re-run from an elevated Administrator Command Prompt ("Run as administrator"). |
| `error=577` (`ERROR_INVALID_IMAGE_HASH`) + `hint=kmcs-signature-required` | Windows x64 KMCS rejected an unsigned or untrusted `G7.SYS` signature. | Sign `G7.SYS` through the parent signing workflow and ensure the trust chain is valid on the guest. Inspect `Event Viewer -> Applications and Services Logs -> Microsoft -> Windows -> CodeIntegrity -> Operational`. |
| `error=1275` (`ERROR_DRIVER_BLOCKED`) + `hint=driver-blocked` | OS policy blocked loading `G7.SYS`. | Check `System` and `CodeIntegrity` event logs for the exact policy reason. |
| `error=20` (`ERROR_BAD_UNIT`) / `error=433` (`ERROR_NO_SUCH_DEVICE`) + `hint=hardware-not-present` | `G7.SYS` loaded into `DriverEntry` and refused startup because the J516c AuroraCsm ROM banner (`0xFE000`) or `GXP1` descriptor (`0xFD080`) was absent or invalid (expected on a generic PC; `probe` exits `3`). | Expected refusal on non-J516c/non-AuroraCsm hosts. On J516c, verify AuroraCsm firmware revision publishes `GXP1`. |
| `error=50` (`ERROR_NOT_SUPPORTED`) + `hint=os-rejected` | `G7.SYS` `DriverEntry` rejected the OS version/product type. | Verify guest is Vista, 7, 8, or 8.1 x64 Workstation. |
| `error=80` (`ERROR_FILE_EXISTS`) + `hint=file-collision` | `System32\drivers\G7.SYS` already exists. `G7CTL.EXE` refuses to overwrite it. | Inspect with `G7CTL.EXE status` and `sc qc G7`; stop/remove an existing Glass7 installation with `G7CTL.EXE stop` before re-running. |
| `error=1073` (`ERROR_SERVICE_EXISTS`) / `error=1072` (`ERROR_SERVICE_MARKED_FOR_DELETE`) | A service named `G7` already exists or is awaiting closure of an open SCM/device handle. | Run `sc query G7` and `sc qc G7`; close any open clients (`\\.\Glass7` handles) and any open `services.msc`/SCM handles, then retry. |
| `cleanup=refused` / `cleanup=file-retained` | Stop/delete failed, typically because a client still holds an open `\\.\Glass7` handle. | Close all client processes (SMC/Wi-Fi/panel tools), verify `sc query G7` reports `STOPPED`, then run `G7CTL.EXE stop`. |

### Read-Only OS Inspection Commands

```bat
sc query G7
sc qc G7
wevtutil qe System /q:"*[System[Provider[@Name='Service Control Manager']]]" /c:10 /rd:true /f:text
```
