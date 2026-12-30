# Glass7 Opt-In Desktop DHCP Readiness & Recovery Tool (`network.cmd`)

Bounded, opt-in desktop network readiness and DHCP recovery helper for shared
Windows Vista SP2 (`6.0`), Windows 7 SP1 (`6.1`), and
Windows 8.1 (`6.3`) x64 disposable guests running under the approved DHCP-only
firmware (`--nic e1000 --boot-join` or interactive radio builds).

## Motivation & Scope Boundary

- Cold Windows 7 SP1 and Windows 8.1 x64 boots on the translated single-CPU
  J516c guest occasionally reach the desktop shell with the built-in radio
  associated before guest boot (`[G9BOOT] link=1 before guest`) but without an
  active IPv4 DHCP lease (PnP adapter startup still settling, `Dhcp` service
  delayed, or initial `DHCPDISCOVER` timed out into `NO_LEASE` or APIPA
  `169.254.0.0/16`).
- `network.cmd` does **not** select networks, store or pass profiles or
  credentials, call `G7WIFI` join/disconnect/scan operations, modify static IP
  configuration, change service startup types, or disable/re-enable adapters.
- Readiness is determined **strictly** by fresh `G7WIFI.EXE /status` verdicts
  (which query the live `\\.\Glass7` `G9WB` bridge and read-only inbox
  `IPHLPAPI.dll` IPv4 DHCP state). `ipconfig` exit codes and wait intervals are
  never treated as proof of success.
- Zero files, profiles, registry keys, credentials, network names, adapter
  names, GUIDs, MAC addresses, hostnames, or IP addresses are output or
  persisted.

## Pre-Implementation Failure Modes

Documented prior to implementing and testing `tools/lab/network.cmd` per
`AGENTS.md`.

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| N1 | Accidental execution without opt-in, on non-NT6 OS (Win10/11), on x86, inside Windows PE (`MiniNT`), or without elevation | Require explicit `--opt-in-dhcp` or `--status-only` (reject missing, unknown, or conflicting arguments with exit `2`). Require Administrator (`fltmc.exe`), AMD64 (`Sysnative` when WOW64), `CurrentVersion` in `{6.0, 6.1, 6.2, 6.3}` with `CurrentMajorVersionNumber` absent, and `Control` readable with `Control\MiniNT` absent. Support `--require-disposable` to enforce `disposable.nt6`. |
| N2 | Privacy leak of SSIDs, BSSIDs, IPv4/IPv6 addresses, gateways, DNS/DHCP servers, MACs, adapter names/GUIDs, hostnames, usernames, local paths, or credentials | Redirect all inbox tool output (`fltmc`, `reg`, `sc`, `ipconfig`, `ping`) to `nul` or parse only closed static tokens. Validate every `G7WIFI.EXE /status` field against closed allowlists/integers before recording. Emit only fixed `G7NET_*` enum/integer pairs on stdout (and fixed `[G7LAB] net_*` tokens on COM1 only when `--com1` is passed). Write zero temp or log files. |
| N3 | False-positive readiness from `ipconfig /renew` exit `0` or blind sleeps | Never treat `ipconfig` return status or elapsed sleeps as readiness. Exit `0` only after a fresh `G7WIFI.EXE /status` confirms `G7WIFI_MODE=STATUS`, `DHCP_VERDICT=LEASED`, `DHCP_LEASED>=1`, `DHCP_LINK_UP>=1`, `DHCP_ENABLED>=1`, and (when bridge is active) `BRIDGE_STATE=OK`, `WIFI_STATE=CONNECTED`, `WIFI_CONNECTED=1`. |
| N4 | Masking offline firmware or unassociated radio as a DHCP timeout | Fail fast on `BRIDGE_STATE=UNAVAILABLE` (exit `10`, offline firmware without `G9WB`), `BRIDGE_STATE=ACCESS_DENIED` (exit `3`), and when `BRIDGE_STATE=OK` with `WIFI_STATE` in `{OFFLINE, DISCONNECTED, LINK_LOST}` (exit `12`). Bound retries on transient `BRIDGE_STATE=IN_USE`/`IO_ERROR` or `WIFI_STATE=JOINING`/`SCANNING`. Enforce `BRIDGE_STATE=OK` when `--require-bridge` is set. |
| N5 | Destructive mutation of static IP configuration or service config | Zero `netsh`, `sc config`, or registry writes. Fail closed (exit `14`) on `DHCP_VERDICT=STATIC` with `DHCP_ENABLED=0` or any adapter set with `DHCP_ENABLED=0`. Never run `ipconfig /release` if `DHCP_STATIC>0` or `DHCP_LEASED>0`. Attempt `sc start nsi` / `sc start Dhcp` at most once each, only if currently `STOPPED`. |
| N6 | Unbounded hang on slow PnP install, unreachable DHCP server, clock jump, or non-interactive stdin | Never use `timeout.exe` (fails when stdin is redirected in logon tasks); use loopback `ping -n <N+1> 127.0.0.1 >nul 2>&1` for short bounded pauses only. Enforce all three caps: `--max-seconds` (default `90`, range `10..240`), `--max-attempts` (default `3`, range `1..6`), and a hard loop ceiling (`80`). Handle `%TIME%` octal `08`/`09`, midnight rollover, and backward RTC steps safely. |
| N7 | `cmd.exe` batch parsing hazards (CRLF `goto`, delayed-expansion `!`, `for /f` quote stripping, trailing-digit `1>` redirection, COM1 open error) | Ship strict CRLF ASCII. Keep `DisableDelayedExpansion` globally and avoid reading mutated `%VAR%` inside `(...)` blocks. Run `for /f` commands after `pushd` without leading quotes. Use leading redirection `2>nul (>\\.\COM1 echo ...)` so trailing digits are never captured as file descriptors and missing `COM1` never prints errors or alters exit codes. |
| N8 | Ambiguous attribution between automatic boot lease and tool-triggered recovery | Perform a read-only `G7WIFI.EXE /status` probe first. Exit immediately with `G7NET_REASON=LEASED_INITIAL` (`G7NET_RENEWALS=0`) if already leased. Distinguish `LEASED_AFTER_WAIT` (PnP/link settle without `ipconfig`) from `LEASED_RECOVERED`. When `--com1` is enabled, emit `net_start` before any action and `net_action` immediately before each `sc start` or `ipconfig` call so serial captures preserve exact ordering relative to firmware `DHCPACK` and blocked-source markers. |
| N9 | Collision with `receipt.py` / `guard.py` serial fault markers | Never emit `[G7LAB] FAIL`, `[G7LAB] signing_failed`, `[G7LAB] controller=`, or `[G7LAB] sensor_probe_failed`. Use distinct `[G7LAB] net_start`, `[G7LAB] net_action`, and `[G7LAB] net_done` markers only. |

## Usage

```cmd
network.cmd --opt-in-dhcp [--max-seconds <10..240>] [--max-attempts <1..6>] ^
            [--require-bridge] [--require-disposable] [--com1] ^
            [--g7wifi-dir <dir>]

network.cmd --status-only [--require-bridge] [--require-disposable] [--com1] ^
            [--g7wifi-dir <dir>]
```

- `--opt-in-dhcp`: Explicit opt-in for bounded desktop readiness and recovery.
- `--status-only`: Strictly read-only single probe (`G7WIFI.EXE /status` plus
  read-only `sc query Dhcp`); zero waits, zero service starts, zero `ipconfig`.
- `--max-seconds <N>`: Wall-clock budget in seconds (`10..240`, default `90`).
- `--max-attempts <N>`: Maximum `ipconfig` recovery cycles (`1..6`, default `3`).
- `--require-bridge`: Require `BRIDGE_STATE=OK` (recommended from `RUN.CMD`
  while `G7CTL.EXE start` is active; omit for standalone desktop runs after
  `G7CTL.EXE stop`, where `G7WIFI.EXE /status` still supplies read-only
  `IPHLPAPI` `DHCP_*` verdicts).
- `--require-disposable`: Require `disposable.nt6` beside `network.cmd` or
  `G7WIFI.EXE`.
- `--com1`: Emit compact, identifier-free `[G7LAB] net_*` markers to `\\.\COM1`.
- `--g7wifi-dir <dir>`: Override the directory containing `G7WIFI.EXE` (default
  search order: script directory, `G7LAB\` under script directory,
  `C:\Glass7\G7LAB\`).

## Recovery Flow (`--opt-in-dhcp`)

1. Run read-only `G7WIFI.EXE /status`. If already leased (and radio connected
   when bridge is active), exit `0` immediately (`LEASED_INITIAL`, zero actions).
2. Fail fast on `BRIDGE_STATE=UNAVAILABLE`, `BRIDGE_STATE=ACCESS_DENIED`,
   `BRIDGE_STATE=NO_DRIVER` (when `--require-bridge`), `WIFI_STATE` in
   `{OFFLINE, DISCONNECTED, LINK_LOST}`, or `DHCP_VERDICT=STATIC` with
   `DHCP_ENABLED=0`.
3. While `DHCP_VERDICT` is `NO_ADAPTER` or `LINK_DOWN`, allow inbox PnP driver
   initialization (`e1g6032e.sys`) to settle in bounded 4 s polls without
   running `ipconfig` (starting `nsi`/`Dhcp` at most once if `STOPPED`).
4. When link is up with `DHCP_ENABLED>=1` and `DHCP_VERDICT` is `NO_LEASE` or
   `APIPA`:
   - Ensure `nsi` and `Dhcp` services are running (at most one `sc start` each
     if `STOPPED`, followed by a re-probe before calling `ipconfig`).
   - On the first `NO_LEASE` observation, allow one 3 s grace re-probe in case
     Windows' initial boot DHCP handshake is completing.
   - Attempt 1: gentle `ipconfig.exe /renew >nul 2>&1`, then immediately
     re-verify with `G7WIFI.EXE /status`.
   - Attempts 2..`max-attempts` (only if still unleased, within budget, and
     `DHCP_STATIC=0` and `DHCP_LEASED=0`): `ipconfig.exe /release >nul 2>&1`,
     2 s settle, `ipconfig.exe /renew >nul 2>&1`, then re-verify with
     `G7WIFI.EXE /status`. (If `DHCP_STATIC>0`, run `/renew` only.)
   - Between failed recovery attempts, apply bounded backoff (3 s, 5 s, 7 s)
     and re-probe before issuing another `ipconfig`.

## Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | Verified active DHCP lease (`DHCP_VERDICT=LEASED` and radio connected when bridge active) |
| `2` | Invalid, missing, or conflicting arguments (including missing opt-in flag) |
| `3` | Not elevated as Administrator, or `BRIDGE_STATE=ACCESS_DENIED` |
| `4` | Unsupported architecture (not AMD64) or missing native inbox tool |
| `5` | Unsupported OS (not installed desktop NT 6.0–6.3, or Windows PE `MiniNT`) |
| `6` | Missing `G7WIFI.EXE` or missing `disposable.nt6` (with `--require-disposable`) |
| `7` | `G7WIFI.EXE /status` failed or returned incomplete/invalid fields |
| `10` | Firmware radio bridge unavailable (`BRIDGE_STATE=UNAVAILABLE`, offline firmware) |
| `11` | Bridge missing (`NO_DRIVER` with `--require-bridge`), contended (`IN_USE`), or `IO_ERROR` |
| `12` | Radio offline, not associated, or status timeout/error |
| `14` | DHCP disabled or static-only configuration (refuses static mutation) |
| `15` | No Ethernet/Wi-Fi adapter present after bounded PnP settle |
| `16` | Adapter link remained down after bounded settle |
| `17` | No DHCP lease obtained within bounded recovery budget |
| `18` | Adapter remained in APIPA (`169.254.x.x`) fallback after bounded recovery budget |
| `19` | Windows DHCP status API unavailable (`DHCP_VERDICT=UNAVAILABLE`) |

## Integrating via `RUN.CMD` (`bundle.py` and `offline.cmd`)

Keep the default offline bundle and offline boot behavior completely unchanged.

1. **`tools/lab/bundle.py`**:
   - Keep `network.cmd` out of the default offline payload.
   - Behind an explicit opt-in flag (for example `--network-check`, mutually
     exclusive with offline-only checks such as `--display-check`), copy
     `tools/lab/network.cmd` into `drivers / "NETWORK.CMD"` (alongside
     `G7WIFI.EXE` and `disposable.nt6` inside `C:\Glass7\G7LAB\`) and include
     it in `payload.sha256`.
2. **`tools/lab/offline.cmd` (staged as `C:\Glass7\RUN.CMD`)**:
   - Invoke `NETWORK.CMD` in `:probe` **while `G7.SYS` is loaded**
     (`%bridge%==0`), **before** `G7REPORT.EXE` and `G7CTL.EXE stop`, gated on
     `if exist NETWORK.CMD`.
   - Running while `G7.SYS` is loaded lets `G7WIFI.EXE /status` verify `G9WB`
     radio association (`--require-bridge`) and fail fast (`code=10`) if
     accidentally booted under offline firmware.
   - Running before `G7REPORT.EXE` ensures `[G7LAB] net_start` and
     `[G7LAB] net_done` arrive on COM1 before `G7REPORT.EXE` emits the desktop
     and driver markers that allow `guard.py` to close the session. Serial
     capture ordering against `[G9BOOT] DHCPACK for onboard adapter` and
     `[G7LAB] net_action` still distinguishes automatic boot leases
     (`LEASED_INITIAL`, `renewals=0`) from tool-triggered recovery
     (`LEASED_RECOVERED`, `renewals>=1`).

Example integration in `:probe` of `offline.cmd` (no delayed expansion needed):

```cmd
if "%bridge%"=="0" if exist NETWORK.CMD call NETWORK.CMD --opt-in-dhcp --require-disposable --require-bridge --max-attempts 1 --max-seconds 90 --com1 >nul 2>&1
G7REPORT.EXE
set "result=%errorlevel%"
if "%bridge%"=="0" G7CTL.EXE stop >stop.txt 2>&1
exit /b %result%
```

- Redirecting stdout to `>nul 2>&1` avoids adding any file writes on the
  volatile COW disk while `--com1` writes the identifier-free `[G7LAB] net_*`
  timeline directly to `\\.\COM1` (inner `>\\.\COM1` overrides outer `>nul`).
  Redirecting stdout to a file is also privacy-safe (`G7NET_*` closed enums and
  integers only) if guest-side inspection is desired.
- Using `--max-attempts 1` keeps recovery to a single gentle `ipconfig /renew`
  (no `/release`); raising `--max-attempts` to `2` or `3` enables
  `/release`+`/renew` escalation when `DHCP_STATIC=0` and `DHCP_LEASED=0`.
- `receipt.py` independently requires firmware association, `DHCPACK`, blocked
  post-lease source traffic, and `[G7LAB] net_start` followed by
  `[G7LAB] net_done ready=1 code=0 reason=LEASED_(INITIAL|AFTER_WAIT|RECOVERED)
  bridge=OK wifi=CONNECTED dhcp=LEASED probes=... renewals=... elapsed_s=...`.

## Qualification Scope

- **Host-side static & simulated checks**: verify strict CRLF/ASCII formatting,
  `cmd.exe` syntax/quoting/label/redirection hygiene, schema alignment with
  `drivers/wifi/cli_modes.c` and `dhcp_status.c`, privacy isolation, and
  state-machine transitions across mocked NT 6.0–6.3 environments.
- **Not established by host checks**: live Windows Vista SP2, 7 SP1, 8, and
  8.1 x64 `cmd.exe` execution, real `e1g6032e.sys` PnP timing, real `G7WIFI.EXE`
  pipe behavior, and J516c BCM4388 DHCP recovery. Those require disposable
  on-device hardware runs recorded with `guard.py` and `receipt.py`.
