# Glass7 Bring-Up Doctor (`G7DIAG.EXE`)

`G7DIAG.EXE` is a single freestanding PE32+ (`-nostdlib`, `console:6.0`) bring-up
diagnostic designed for Windows Vista SP2 (6.0.6002), Windows 7 SP1 (6.1.7601),
and Windows 8.1 Update (6.3.9600) x64 on Apple Silicon M1–M6 hardware.

## Build

From the `Glass7` root:

```sh
make bringup-x64
```

Output: `build/x64/G7DIAG.EXE`.

## Usage

```cmd
G7DIAG.EXE
G7DIAG.EXE /com1
G7DIAG.EXE /help
```

- Default output streams structured `[G7DIAG]` lines directly to `stdout`.
- `/com1` mirrors each bounded line to `\\.\COM1` with a 2-second write timeout.

## Probes & Streaming Schema

Each section emits immediately so prior results survive even if an experimental
driver stalls later in bring-up:

1. `[G7DIAG] os ...` — True NT version/build/SP/product/arch via `gxp_os.h`
   (`ntdll!RtlGetVersion`), WOW64 flag, and `MiniNT` vs. `GetShellWindow()`
   distinction (`winpe`, `desktop`, `no_shell`, `inconclusive`).
2. `[G7DIAG] cpu ...` — Logical CPU count and per-CPU `SetThreadAffinityMask`
   verification (up to 64 CPUs, always restoring original affinity).
3. `[G7DIAG] bridge ...` — Read-only `\\.\Glass7` identity (`GXP_IOCTL_INFO` +
   `GXP_IOCTL_BOARD_CAPS`: board slug, qualification status, fan count, GPU gen,
   capabilities, bring-up opt-in flag).
4. `[G7DIAG] smc ...` — Live `G9SM` SMC reading validated against the dynamic
   board-expected mask (`B_SOC` always; battery bits iff `GXP_BOARD_CAP_BATTERY`;
   fan 0/1 bits iff `fan_count >= 1/2`).
5. `[G7DIAG] trackpad ...` — Read-only `G9TP` trackpad snapshot (reports `na` on
   desktops without `GXP_BOARD_CAP_TRACKPAD`).
6. `[G7DIAG] pci ...` — Present PCI device count and any non-zero CM problem
   codes by Bus:Device.Function only (never device instance paths).
7. `[G7DIAG] display ...` — Live display mode (`EnumDisplaySettingsA`), dynamic
   WDDM `D3DKMT` driver version, and dynamic `dwmapi.dll` DWM composition state.
8. `[G7DIAG] audio ...` — Dynamic `winmm.dll` `waveOut` device count and present
   `HDAUDIO` codec problem count.
9. `[G7DIAG] net ...` — Dynamic `iphlpapi.dll` adapter count, link-UP count, and
   non-APIPA readiness count (zero IPs, MACs, GUIDs, or SSIDs printed).
10. `[G7DIAG] summary ok=O warn=W fail=F` — Final summary line.

## Exit Codes

- `0` — Zero hard failures (`fail=0`; optional missing subsystems emit `warn`).
- `1` — One or more hard failures (`fail>0`).
- `2` — Invalid command-line arguments.

## Import & Privacy Guarantees

- Static imports are strictly Vista 6.0 inbox DLLs (`KERNEL32`, `USER32`,
  `GDI32`, `ADVAPI32`, `SETUPAPI`, `CFGMGR32`), zero CRT/UCRT.
- Never prints device instance paths, serials, IPv4/IPv6 addresses, MAC
  addresses, adapter GUIDs, Wi-Fi SSIDs, hostnames, or usernames.
- See [G7DIAG_FAILURE_MODES.md](G7DIAG_FAILURE_MODES.md) for the pre-code
  failure-mode analysis.
