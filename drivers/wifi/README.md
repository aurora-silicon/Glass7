# Glass7 Native x64 Wi-Fi Picker, Scan & DHCP Status Utility (`G7WIFI.EXE`)

Native PE32+ AMD64 (Windows Vista, Windows 7, and Windows 8.1 x64 —
NT 6.0–6.3) user-mode Wi-Fi picker, bounded noninteractive scanner/status tool,
signal-bar notification tray, and read-only IPv4 DHCP status utility for the
AuroraCsm `G9WB` built-in radio bridge (`\\.\Glass7`).

See [FAILURE_MODES.md](FAILURE_MODES.md) for the pre-implementation failure
mode analysis.

## Architecture & Scope Boundary

- **Ring-3 utility (`drivers/wifi/` -> `../../build/x64/G7WIFI.EXE`)**:
  - Cross-built with `x86_64-w64-mingw32-gcc` as a freestanding, zero-CRT PE32+
    Windows GUI executable (OS/Subsystem `6.0`, `DYNAMIC_BASE`, `NX_COMPAT`,
    `DIR64` `.reloc`, AMD64 `.pdata` `UNWIND_INFO` v1, zero timestamp).
  - Performs **zero Ring-3 port I/O** and **zero physical BIOS reads**.
  - Communicates with the Glass7 kernel bridge strictly through
    `CreateFileA(GXP_PATH, ...)` (`\\.\Glass7`) and
    `DeviceIoControl(..., GXP_IOCTL_WIFI, ...)`.
  - Reads IPv4 DHCP lease status strictly read-only via inbox `IPHLPAPI.dll`
    (`GetAdaptersInfo`, `GetIfEntry`, `GetPerAdapterInfo`), inspecting Ethernet
    and IEEE 802.11 adapters while ignoring loopback and NT 6.x tunnel adapters.
- **Kernel bridge (owned separately)**:
  - Provides `include/gxp.h` (`GXP_PATH` = `"\\\\.\\Glass7"`, `GXP_IOCTL_WIFI`,
    `GXP_CAP_WIFI`, `GXP_INFO`) and `drivers/bridge/wifi_abi.h` (identical
    `GXP_WIFI_*` fixed-size `METHOD_BUFFERED` ABI).
- **AuroraCsm ARM64 firmware**:
  - Owns the physical Broadcom radio and optional private Keychain autojoin.
  - `G7WIFI.EXE` never accesses Keychain, never stores credentials, and never
    switches networks unattended.

## Supported Modes & Commands

| Command | Mode | Description |
| --- | --- | --- |
| `G7WIFI.EXE` | Interactive GUI + Tray | Opens the Wi-Fi picker window with live Wi-Fi status, privacy-safe DHCP status line, 4-bar signal strength list, WPA2/OPEN join UI, and notification tray icon. |
| `G7WIFI.EXE /tray` | Tray startup | Starts hidden in the Windows notification area (shows window if tray is unavailable). |
| `G7WIFI.EXE /status` | Bounded noninteractive status | Queries `OP_STATUS` (15 s hard cap) and read-only DHCP status, prints privacy-safe `KEY=VALUE` verdicts only, and exits without touching credentials or links. |
| `G7WIFI.EXE /scan` | Bounded noninteractive scan | Runs pre-scan `OP_STATUS`, one bounded `OP_SCAN` (55 s hard cap), mandatory post-scan `OP_STATUS` link-preservation check when connected, and read-only DHCP status; prints privacy-safe counts and verdicts only. |
| `G7WIFI.EXE /traytest` | Offline Explorer tray self-test | Exercises real Explorer `Shell_NotifyIconA` and picker window/resize/hide/destroy lifecycle with zero bridge, radio, or network access (exit `0..63`). |
| `G7WIFI.EXE /radiotest` | Supervised live-radio self-test | Verifies live authenticated link, tray bars, real scan, current-network selection, and clean teardown with zero `OP_JOIN`/`OP_DISCONNECT` mutations (exit `0..66`). |

All switches accept `/` or `-` prefix (case-insensitive) with no extra or
conflicting arguments (invalid arguments exit immediately with code `2`).

When launching `/status` or `/scan` from an interactive `cmd.exe` prompt,
redirect stdout (`G7WIFI.EXE /status > status.txt`) or run from a `.cmd` batch
script / `start /wait G7WIFI.EXE /status` so `cmd.exe` waits for the GUI
subsystem process to finish. Administrator elevation is required on UAC-enabled
NT 6.0–6.3 sessions to open `\\.\Glass7`; unelevated calls fail closed with
`BRIDGE_STATE=ACCESS_DENIED` (exit `15`) while still reporting read-only DHCP
verdicts.

## Noninteractive Privacy Contract (`/status` and `/scan`)

Output lines are strictly `KEY=VALUE` pairs constructed solely from closed
static enum tables and integer counts/signal levels. Neither mode EVER prints
SSIDs, BSSIDs, IPv4 addresses, subnet masks, gateway/DHCP/DNS server IPs, MAC
addresses, adapter GUIDs, hostnames, credentials, or raw firmware strings.

- `/status` exit codes: `0` connected + `DHCP_VERDICT=LEASED`, `1` connected
  without DHCP lease, `2` bad args, `3` not connected, `4` radio offline, `5`
  status timeout, `6` status I/O error, `13..17` bridge open errors
  (`NO_DRIVER`, `IN_USE`, `ACCESS_DENIED`, `UNAVAILABLE`, `IO`), `18` stdout
  write failure.
- `/scan` exit codes: `0` scan completed with valid generation and preserved
  link, `2` bad args, `4` radio offline, `5..6` pre-scan status error, `13..17`
  bridge open errors, `18` stdout write failure, `40` scan while associated
  unsupported, `41..44` firmware scan error (link intact), `45` bridge/transport
  scan error, `46` scan disrupted active connection, `47` post-scan status
  failed, `48` invalid scan generation.

## Build, Verification, and Host E2E Testing

From the Glass7 repository root (once `include/gxp.h` and
`drivers/bridge/wifi_abi.h` are in place):

```sh
make -C drivers/wifi
make -C drivers/wifi verify
make -C drivers/wifi test
```

Before the kernel bridge headers land in `Glass7`, pass private temporary
interim header paths explicitly:

```sh
make -C drivers/wifi GXP_INCDIR=/path/to/temp WIFI_ABI_INCDIR=/path/to/temp all verify test
```
