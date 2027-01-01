# Glass7 Wi-Fi & DHCP Utility Failure Modes (Pre-Implementation Analysis)

This document enumerates how the Glass7 native x64 Wi-Fi picker, scan, and DHCP
status utility (`G7WIFI.EXE` across NT 6.0–6.3: Windows Vista x64, Windows 7
x64, Windows 8.1 x64) can fail. Written before implementation
and isolated/host end-to-end testing per `AGENTS.md`.

Scope boundary: `drivers/wifi/` owns Ring-3 `G7WIFI.EXE` only. The separate
Glass7 kernel bridge owns `include/gxp.h` (`GXP_PATH` = `\\.\Glass7`) and
`drivers/bridge/wifi_abi.h` (matching the GlassXP `GXP_IOCTL_WIFI` / `G9WB`
wire contract). AuroraCsm ARM64 firmware owns the physical Broadcom radio and
optional private Keychain autojoin.

## 1. Ring-3 Bridge Client (`bridge.c` / `bridge.h`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| B1 | Ring-3 privileged I/O (`in`/`out`/`ins`/`outs`) or physical memory access (`0x000FD070`) | Zero port I/O instructions and zero physical BIOS reads in `G7WIFI.EXE` (verified via x64 `objdump -d`). Communicate exclusively through `CreateFileA(GXP_PATH, ...)` (`\\.\Glass7`) and `DeviceIoControl(..., GXP_IOCTL_WIFI, ...)`. |
| B2 | Wrong device path or ABI layout mismatch between Ring-3 x64 client and kernel bridge | Include `gxp.h` (`../../include`) and `wifi_abi.h` (`../bridge`) directly with compile-time assertions verifying `sizeof(ULONG) == 4`, `sizeof(GXP_INFO) == 20`, `sizeof(GXP_WIFI_REQ) == 96`, `sizeof(GXP_WIFI_BASIC_REPLY) == 16`, `sizeof(GXP_WIFI_SEND_REPLY) == 16`, `sizeof(GXP_WIFI_POLL_HEADER) == 20`, and `sizeof(GXP_WIFI_POLL_REPLY) == 6420`. Never hardcode `\\.\GlassXP`. |
| B3 | Missing driver, UAC non-admin access denied, single-owner contention, or absent G9WB capability | Map Win32 errors (`ERROR_FILE_NOT_FOUND`/`PATH_NOT_FOUND` -> `NO_DRIVER`, `ERROR_ACCESS_DENIED` -> `ACCESS_DENIED`, `ERROR_BUSY`/`SHARING_VIOLATION` -> `IN_USE`, `ERROR_NOT_READY`/`DEV_NOT_EXIST`/`NOT_SUPPORTED` -> `UNAVAILABLE`, else `IO`) cleanly and close handle immediately on failed `PROBE` so the single-owner slot is never held while offline. |
| B4 | Stale in-flight kernel op after timeout or previous abnormal exit | If `PROBE` reports `pending != 0`, issue `GXP_WIFI_CMD_CANCEL` before reporting ready. When `bridge_poll()` exceeds `POLL_TIMEOUT_MS` (35 s), issue `GXP_WIFI_CMD_CANCEL` before returning `BRIDGE_POLL_ERR_TIMEOUT`. |
| B5 | Short, truncated, wrong-version, wrong-seq, or unterminated `METHOD_BUFFERED` reply | Validate `returned`, `version == 1`, `size`, `kind`, and `seq == expected` on every reply; force trailing NUL on `generation`, `status`, and `networks`; fail closed with `BRIDGE_POLL_ERR_IO`. |
| B6 | Passphrase lingering in Ring-3 `GXP_WIFI_REQ` stack buffer | Wipe `GXP_WIFI_REQ` with volatile `secure_zero` immediately after `DeviceIoControl` on every code path (success or failure). Wipe static `g_poll_buf` on `bridge_close()`. |
| B7 | 32-bit `GetTickCount()` wraparound after 49.7 days uptime | Always compute elapsed durations via unsigned wrap-safe subtraction `(DWORD)(GetTickCount() - started) < timeout_ms`. |
| B8 | `bridge_close()` issuing `OP_DISCONNECT` and tearing down firmware Keychain autojoin or user link | `bridge_close()` may only send `GXP_WIFI_CMD_CANCEL` when an op is pending and close the handle; it must NEVER send `GXP_WIFI_OP_DISCONNECT`. |

## 2. Wi-Fi Connection, Scan & Recovery State Machine (`wifi_logic.c` / `wifi_logic.h`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| L1 | Malformed scan rows, non-ASCII/control chars in SSID/status, or SSID containing `-50dBm` | Parse `SEC\tRSSI\tSSID` strictly by tab delimiters; sanitize control bytes; parse `connected <SEC> [-NNdBm] [SSID]` strictly left-to-right so SSID contents are never misparsed as RSSI. |
| L2 | Joining wrong network due to stale scan generation or shifted row indices | Track `scan_gen` and require exact `(row_index, sec, ssid)` match before dispatching any user join; refresh scan on `stale scan generation` / `invalid network row`. |
| L3 | Unattended network switching, WPA2->OPEN downgrade, or unauthorized auto-join | Never switch to a different SSID or security mode unattended. Never auto-join on startup. Never cache or persist WPA2 passphrases/PMKs. Automatic rejoin is strictly restricted to the exact same `(OPEN, same_ssid)` explicitly confirmed and joined by the user in the current session; WPA2 recovery is strictly assisted-only. |
| L4 | Auto-rejoin after intentional disconnect or security drop (`roamed`, `bssid changed`, `mic error`, auth failure) | `user_disconnected` cancels and blocks all recovery until explicit user join; security disconnects and auth failures stop recovery fail-closed and require manual user action. |
| L5 | Firmware Keychain autojoin (`WPA2` or `WPA3`) disrupted by startup/manual scan retries | Recognize pre-existing `connected WPA2` and `connected WPA3` links from `OP_STATUS`; never auto-retry a failed scan while `conn_valid == 1`; preserve `"Connected to ..."` status across scans instead of overwriting with `"ok"`. |
| L6 | Transient startup scan failure or bridge hiccup | Retry startup scan with bounded backoff (5 s, 10 s; max 2 retries) only when disconnected; retry transient manual scan once when disconnected; reopen bridge after 3 consecutive status errors. |

## 3. Read-Only DHCP Status Inspector (`dhcp_status.c` / `dhcp_status.h`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| D1 | Privacy leak of IPv4 addresses, subnet masks, gateways, DHCP servers, DNS servers, MACs, adapter GUIDs, descriptions, or hostnames | Inspect `IP_ADAPTER_INFO`, `IP_PER_ADAPTER_INFO`, and `MIB_IFROW` strictly in memory to derive boolean flags, integer counts, and closed verdict enums (`LEASED`, `STATIC`, `APIPA`, `NO_LEASE`, `LINK_DOWN`, `NO_ADAPTER`, `UNAVAILABLE`). Never store or emit any address, MAC, GUID, hostname, or adapter string; volatile-wipe temporary buffers before `HeapFree`. |
| D2 | Vista/7/8.1 virtual tunnel adapters (ISATAP, Teredo, 6to4) or loopback counted as LAN/Wi-Fi DHCP adapters | Filter exclusively to Ethernet (`MIB_IF_TYPE_ETHERNET` = 6) and IEEE 802.11 (`IF_TYPE_IEEE80211` = 71) adapters; ignore loopback (`24`), tunnel (`131`), and PPP (`23`). |
| D3 | APIPA fallback (`169.254.0.0/16`) misreported as an active DHCP lease | Classify `169.254.0.0/16` explicitly as `APIPA` (not a DHCP lease), count it in `apipa_count`, and report `G7_DHCP_APIPA` when no adapter has a real lease. |
| D4 | Disconnected adapter with cached/stale IP misreported as leased | Query `GetIfEntry` (`MIB_IFROW`) per adapter and require operational/connected link (`IF_OPER_STATUS_OPERATIONAL` or `IF_OPER_STATUS_CONNECTED`, `dwAdminStatus == 1`) when `GetIfEntry` succeeds; otherwise classify disconnected adapters cleanly (`LINK_DOWN`). |
| D5 | Buffer-size race or excessive allocation on `GetAdaptersInfo` / `GetPerAdapterInfo` | Retry `ERROR_BUFFER_OVERFLOW` at most 3 times with a strict ceiling (256 KiB); handle `ERROR_NO_DATA` cleanly as `api_ok = 1, adapter_count = 0, verdict = NO_ADAPTER`. |
| D6 | 64-bit `time_t` (`__time64_t`) truncation or invalid lease timestamps in x64 `IP_ADAPTER_INFO` | Keep `LeaseObtained` and `LeaseExpires` as 64-bit signed values; treat a DHCP-enabled operational adapter with configured non-APIPA IPv4 as leased when `has_dhcp_server` is true OR `(LeaseObtained > 0 && LeaseExpires > LeaseObtained)` (and tolerate `has_dhcp_server` even if clock skew gives zero lease delta). |
| D7 | Mutating network/DHCP state (release/renew/registry write) | Strictly read-only: use only `GetAdaptersInfo`, `GetIfEntry`, and `GetPerAdapterInfo`; never call `IpReleaseAddress`, `IpRenewAddress`, or write registry/disk. |

## 4. Bounded Noninteractive `/status` and `/scan` Modes (`cli_modes.c` / `cli_modes.h`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| C1 | Privacy leak of SSID, BSSID, IP, MAC, gateway, DNS, passphrase, or raw firmware text in `/status` or `/scan` output | Emit ONLY fixed `KEY=VALUE` lines whose values come exclusively from closed static enum strings or formatted integers (`WIFI_CONNECTED`, `WIFI_SECURITY`, `WIFI_BARS`, `SCAN_TOTAL`, `SCAN_WPA2`, `SCAN_OPEN`, `SCAN_WPA3`, `SCAN_OTHER`, `DHCP_VERDICT`, counts). Never emit raw `status_buf`, `networks_buf`, SSIDs, or addresses. |
| C2 | Unbounded hang on unresponsive bridge or firmware stuck in `"scanning"` | Enforce strict wrap-safe wall-clock deadlines (`/status`: 15 s max with at most 3 settling re-polls; `/scan`: 45 s total max with single 35 s scan cap). Cancel pending op and close bridge cleanly on timeout. |
| C3 | Unattended network switch, join, disconnect, or credential prompt in `/status` or `/scan` | Hard-block `OP_JOIN` and `OP_DISCONNECT`; never open GUI windows, tray icons, or `MessageBoxA`; never read or write credentials/files/registry. |
| C4 | `/scan` silently disrupting an existing firmware Keychain autojoin or user link | Perform pre-scan `OP_STATUS`; if connected, ALWAYS perform a mandatory post-scan `OP_STATUS` (after 250 ms settle) and verify exact `(sec, ssid)` preservation (`SCAN_LINK_PRESERVED=1` vs `0` with exit code `46`), scrubbing the transient in-memory comparison SSID before exit. |
| C5 | GUI subsystem stdout broken when redirected (`> file`) OR when run in console (`cmd.exe`) OR headless (no console) | Check `GetStdHandle(STD_OUTPUT_HANDLE)` + `GetFileType != FILE_TYPE_UNKNOWN` first so redirected files/pipes work directly; only call `AttachConsole(ATTACH_PARENT_PROCESS)` when no valid stdout handle exists; if still no console/redirect (headless), do not fail on output and still return the exact exit code. Return exit `18` only if writing to a valid stdout handle fails. |
| C6 | Ambiguous or conflicting CLI flags (e.g. `/scan /status`, `/status foo`) | Strict token parser rejecting unknown/extra/conflicting flags with exit code `2` before opening the bridge or creating any window. |

## 5. NT 6.0–6.3 x64 Picker UI, Signal Bars, and Tray (`g7wifi.c`, `tray.c`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| U1 | Passphrase lingering in Win32 EDIT control or undo buffer | Overwrite EDIT text with spaces, wipe scrub buffer, set `""`, and send `EM_EMPTYUNDOBUFFER` on hide, close, selection change, refresh, disconnect, join send, `WM_DESTROY`, and `WM_ENDSESSION`. |
| U2 | SSID or secret leaked into tray tooltip, logs, files, or registry | Tray tooltip strictly formats state + bars + dBm only (never SSID); zero credential persistence, zero file/registry writes. |
| U3 | Accidental unencrypted OPEN join | Require explicit `MessageBoxA(..., MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2)` confirmation before submitting OPEN join; defer timer ticks while modal is open. |
| U4 | Multiple interactive picker instances contending for single-owner `\\.\Glass7` | Guard interactive mode with `Glass7WifiPicker` mutex + `FindWindowA("G7WifiPickerWnd", NULL)` -> post `WM_WIFI_SHOW` and exit `0`. |
| U5 | x64 `NOTIFYICONDATAA` size mismatch or invisible monochrome tray bars on dark Vista/7/8.1 Aero taskbar | Use `NOTIFYICONDATAA_V1_SIZE` (compile-time asserted `104u` on `_WIN64`). Render crisp 16x16 high-contrast color/alpha signal-bar icons via `CreateDIBSection` + `CreateIconIndirect` (bright bars with dark outline visible on both dark Aero and light Classic/VGA taskbars) with immediate bitmap cleanup and 1-bpp `CreateIcon` fallback. |
| U6 | Stranded invisible window on Explorer crash/absence | Hide to tray on Close/Minimize only when `tray_available()` succeeds; handle `TaskbarCreated` to re-register icon after Explorer restart; clean up on `WM_ENDSESSION`. |
| U7 | 64-bit Win32 cast or stack-probe faults (`-nostdlib`) | Use `(HMENU)(UINT_PTR)` and `(HBRUSH)(UINT_PTR)` casts; keep all large buffers (`WifiController`, `GXP_WIFI_POLL_REPLY`, `G7DhcpSummary`) in static `.bss` so every stack frame stays well under 4 KiB (zero `___chkstk_ms`). |

## 6. Offline `/traytest` and Supervised `/radiotest` Self-Tests (`traytest.c`, `radiotest.c`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| T1 | Radio, bridge, network, or fake-data activity during `/traytest` | Never open `\\.\Glass7`, never call `dhcp_query_status()` (keep strictly offline), never arm timers, never inject fake networks/RSSI/credentials; verify all 14 child controls, Explorer tray add/modify/activate/hide/delete lifecycle, and post-delete Explorer rejection probe (`0..63`). |
| R1 | Credential mutation, link switch, or secret logging during `/radiotest` | Hard-block `OP_JOIN`, `OP_DISCONNECT`, `MessageBoxA`, and auto-recovery; verify live authenticated connection, tray bars before/after scan, exact current-network selection only (rejecting OPEN evil twins), close-to-tray, and clean handle/icon teardown (`0..66`). |

## 7. Cross-Build, PE32+ Integrity, and Scope Independence (`Makefile`, `e2e_host_test.c`, `tools/lab/imports.py`, `tools/lab/receipt.py`)

| ID | Failure Mode | Required Mitigation / Verification |
| --- | --- | --- |
| P1 | Sibling repo build/runtime dependency (referencing `../GlassXP` or `\\.\GlassXP`) | Default `Makefile` uses only `../../include` and `../bridge` (overridable only for interim testing before the bridge lands). Verify zero `GlassXP` path or device-name references in sources, Makefile, and built PE binary strings. |
| P2 | Non-PE32+, wrong subsystem/OS version, missing `.pdata` unwind info, missing `.reloc` with `DYNAMIC_BASE`, invalid checksum, W+X section, or CRT/post-Vista imports | Build with `x86_64-w64-mingw32-gcc -nostdlib`, subsystem `windows:6.0`, OS `6.0`, `--enable-reloc-section --dynamicbase --nxcompat --disable-high-entropy-va --no-insert-timestamp`, retain `.pdata` UNWIND_INFO v1, and verify NT 6.0–6.3 x64 import resolution via `tools/lab/imports.py`, security/privacy logic via `drivers/wifi/e2e_host_test.c` (`make -C drivers/wifi test`), and live guest execution via `tools/lab/receipt.py --require-network`. |
