# Glass7 Native x64 SMC Power, Thermal, Fan & Input Utility (`G7SMC.EXE`)

Single native AMD64 (`PE32+`) read-only battery, fan, temperature and input availability utility for **Windows Vista SP2 (`6.0.6002`)**, **Windows 7 SP1 (`6.1.7601`)**, and **Windows 8.1 (`6.3.9600`)** running under AuroraCsm on Apple silicon.

`G7SMC.EXE` reuses the GlassXP read-only bridge wire ABI via [`../../include/gxp.h`](../../include/gxp.h) with unchanged `GXP_*` symbols (`GXP_PATH`, `GXP_IOCTL_SMC`, `GXP_IOCTL_TRACKPAD`, `GXP_IOCTL_INFO`, `GXP_VERSION`, `GXP_CAP_SMC`, `GXP_CAP_TRACKPAD`, `GXP_INFO`).

## Safety, Privacy & Architectural Boundaries

- **Strictly read-only**: Opens `GXP_PATH` solely with `GENERIC_READ` and `FILE_SHARE_READ | FILE_SHARE_WRITE`, sends zero input bytes to every IOCTL, and closes the handle immediately after each poll so the kernel driver can be stopped, updated, or uninstalled cleanly.
- **Firmware owns cooling and hardware**: Never writes SMC keys, never overrides fan targets, never alters thermal limits, never modifies OS power/input settings, never injects input, never installs keyboard/mouse hooks, never plays audio, never vetoes `WM_POWERBROADCAST`, and never forces shutdown.
- **Zero Ring-3 hardware I/O**: Contains zero x86/x64 `in`/`out`/`ins`/`outs` port I/O instructions, zero privileged instructions, and zero hardcoded guest physical BIOS addresses (`0x000FD000`, `0x000FD040`, `0x000FD080`, `0x000FE000`, `0x000E0000`).
- **Privacy-safe reports**: Emits strictly fixed ASCII keys, bounded numeric readings, and fixed enum tokens. Never emits physical/virtual addresses, device paths, local `/out` paths, `GXP_INFO.chip`/`board` hardware IDs, Mac model names, hostnames, usernames, domains, SIDs, volume serials, MAC addresses, `szCSDVersion` free text, SMC key names, or typed keys/keycodes.
- **Single NT 6.0–6.3 AMD64 binary**: Native `PE32+` (`OSVersion 6.0`, `SubsystemVersion 6.0`, `Windows CUI`, `-nostdlib`, zero CRT), statically importing only Windows Vista SP2-present exports from `KERNEL32.dll`, `USER32.dll`, `GDI32.dll`, and `SHELL32.dll`, with an embedded AMD64 `RT_MANIFEST` (`Vista` / `7` / `8` / `8.1` `<supportedOS>` GUIDs + `asInvoker`) and `RT_VERSION` resource.

## Failure Modes (Documented Before Implementation)

1. **FM-01 — Windows 8.1 (`NT 6.3`) `GetVersionEx` version-lie and UAC virtualization**: Without an embedded `RT_MANIFEST` declaring `<supportedOS>` GUIDs for Vista (`6.0`), Windows 7 (`6.1`), and Windows 8.1 (`6.3`), Windows 8.1 makes `GetVersionExA` report `6.2.9200` instead of `6.3.9600`; without `<trustInfo><requestedExecutionLevel level="asInvoker"/>`, Vista–8.1 may apply UAC virtualization or installer heuristics, whereas `requireAdministrator` would break non-interactive `/probe`.
   - *Mitigation*: Embed a deterministic AMD64 `RT_MANIFEST` (`ID 1`) declaring all four NT 6.0–6.3 GUIDs (omitting Windows 10/11 GUIDs), `asInvoker`, and `dpiAware`; dynamically resolve `ntdll!RtlGetVersion` as the primary unshimmed kernel version source; cross-check `RtlGetVersion` against `GetVersionExA` (`os_manifest_version_match=yes|no`); and audit the embedded manifest XML directly inside `.rsrc`.
2. **FM-02 — Unsupported OS, Server editions, or non-AMD64 host**: Running on NT 5.x (Win2000/XP/XP x64), Windows 10/11 (`major >= 10`), Windows Server 2008/2008 R2/2012/2012 R2 (`wProductType != VER_NT_WORKSTATION`), or non-AMD64 hosts must never open the bridge.
   - *Mitigation*: Require `VER_PLATFORM_WIN32_NT`, `PROCESSOR_ARCHITECTURE_AMD64`, `VER_NT_WORKSTATION`, `major == 6`, and `minor <= 3` before calling `CreateFileA`; fail closed with exit code `10` (`UNSUPPORTED_OS`) and zero bridge I/O. Separately report `os_baseline_match=yes|no` against Vista SP2 (`6.0.6002` SP>=2), Win7 SP1 (`6.1.7601` SP>=1), and Win8.1 (`6.3.9600`).
3. **FM-03 — Vista SP2 (`NT 6.0`) PE32+ ABI floor regressions**: Setting PE OS/Subsystem version above `6.0`, statically importing Windows 7+/8+ APIs or CRT/UCRT DLLs, enabling `HIGH_ENTROPY_VA`, stripping `.reloc` while setting `DYNAMIC_BASE`, stripping `.pdata` AMD64 unwind info, or triggering `__chkstk_ms` under `-nostdlib` breaks loading or stability on Vista SP2–8.1.
   - *Mitigation*: Link freestanding PE32+ AMD64 (`OSVersion 6.0`, `SubsystemVersion 6.0`, `WINDOWS_CUI`, `DYNAMIC_BASE | NX_COMPAT`, `HIGH_ENTROPY_VA` clear, non-empty DIR64 `.reloc`, valid v1 `.pdata`, zero timestamp, zero W+X sections), keep local stack frames `< 2 KiB`, enforce a strict Vista SP2 static import allowlist, and verify byte-for-byte deterministic dual-build SHA-256.
4. **FM-04 — Unauthorized Ring-3 hardware access, writes, or handle leaks**: Direct port I/O, physical memory access, `GENERIC_WRITE` device open, non-zero IOCTL input buffers, or leaked handles violate read-only safety and block driver unload/upgrade.
   - *Mitigation*: Open `GXP_PATH` strictly read-only, send zero input bytes, close every device handle before returning from each poll, and audit disassembly and raw binary bytes for zero `in`/`out`/privileged instructions and zero BIOS physical addresses.
5. **FM-05 — Missing bridge driver, UAC access denied, or open failure**: `CreateFileA(GXP_PATH, ...)` failing with `ERROR_FILE_NOT_FOUND`/`ERROR_PATH_NOT_FOUND` or `ERROR_ACCESS_DENIED` must fail closed immediately without sleeping or retrying with `GENERIC_WRITE`.
   - *Mitigation*: Record only the numeric Win32 error code, report `driver_not_found`/`access_denied`/`open_failed`, suppress bridge fields to `unavailable`, still report read-only Win32 power & Win32 input availability, exit `3` (`DRIVER_UNAVAILABLE`) in `/probe`, and retry automatically on subsequent timer ticks in tray/GUI mode.
6. **FM-06 — IOCTL transport error or unexpected output size**: `DeviceIoControl` failing or returning `!= 32` bytes for `GXP_IOCTL_SMC` (`!= 16` for `GXP_IOCTL_TRACKPAD`, `!= 20` for `GXP_IOCTL_INFO`) must discard zero-initialized receive buffers and fail closed.
   - *Mitigation*: Close the handle immediately, reset tracking, and exit `4` (`IOCTL_ERROR`) on SMC transport failure.
7. **FM-07 — `G9SM` header/schema mismatch, torn seqlock, `seq == 0`, or empty/metadata-only mask**: Invalid magic (`!= "G9SM"`), version (`!= 1`), size (`!= 32`), non-zero undefined validity bits (`valid & 0xFC00`), non-zero reserved bytes (`28..31`), persistent odd seqlock (after 8 bounded retries), `seq == 0`, `valid == 0`, or a mask with zero live power/thermal/fan sensor bits (`B_BATT|B_EXT|B_CHG|B_SOC|B_BTMP|B_F0|B_F1`) must never be treated as live.
   - *Mitigation*: Reject with explicit status token and exit `5` (`INVALID_RECORD`). In `/probe`, transient boot-warmup states (`seq_zero`, `unstable`, `no_valid_fields`, and bridge `ERROR_NOT_READY` / `STATUS_DEVICE_NOT_READY` before the first `PollLegacyPower` tick) may retry within the bounded poll loop so an immediately post-boot guest can converge without false-failing, while still exiting `5` (or `4` for persistent `ERROR_NOT_READY`) if they persist.
8. **FM-08 — Out-of-range `G9SM` values vs garbage in unset validity bits**: Any valid field outside its accepted physical bounds (`battery > 100`, `external_power > 1`, `charging > 1`, `fan_policy > 2`, `soc_temp < -40.0 C` or `> 150.0 C`, `batt_temp < -40.0 C` or `> 100.0 C`, `fan_rpm > 20000`, `fan_max == 0` or `> 20000`) must be replaced with `invalid` and fail `/probe` with exit `6` (`RANGE_ERROR`). Garbage bytes whose validity bit is unset must be ignored and reported as `unavailable`.
9. **FM-09 — False-positive `/probe` exit `0` on unconfirmed sample, frozen sequence, or unbounded runtime**: Returning exit `0` on 1 poll (before confirming sequence advancement), hanging indefinitely, or stalling on large poll intervals violates the `/probe` contract.
   - *Mitigation*: Require `/polls` in `2..16` (default `5`), `/interval` in `250..5000` ms (default `1000` ms), and enforce a hard `30000` ms wall-clock ceiling via 64-bit `GetTickCount64()`. Return exit `0` **only** after observing at least two distinct valid even sequence numbers (`seq != first_seq`, wraparound-safe across `0xFFFFFFFE -> 0x00000002`) with `bad_mask == 0`, live sensor bits set, and `!stale`; stop early once live advancement is confirmed; otherwise exit `7` (`STALE`) or the specific non-zero error code.
10. **FM-10 — Input availability conflation or lazy `G9TP` false failures**: AuroraCsm populates `G9TP` lazily on the first trackpad scroll event (`GXP_IOCTL_TRACKPAD` may return `ERROR_NOT_READY` or `ERROR_CRC` even when `GXP_CAP_TRACKPAD == 1`), and desktop or non-MTP configurations clear `GXP_CAP_TRACKPAD`. Input unavailability must never break a valid live power `/probe`, and available input must never mask a missing/invalid/stale power `/probe`.
    - *Mitigation*: Probe input independently via `GXP_IOCTL_INFO` capability bits, `GXP_IOCTL_TRACKPAD` 16-byte `G9TP` schema validation, and read-only Win32 metrics (`SM_MOUSEPRESENT`, `SM_CMOUSEBUTTONS`, `SM_MOUSEWHEELPRESENT`, `GetKeyboardType(0)`). Report `input.*` fields separately (`ok`, `awaiting_event`, `not_supported`, or wire error) while keeping `/probe` exit code `0` strictly gated on valid live power.
11. **FM-11 — Hardware assumptions, thermal band hysteresis, and stalled-fan false positives**: Desktop Macs have no battery and fanless Macs have no fans.
    - *Mitigation*: Gate every display/output strictly by `valid_mask`; accept partial live power as `PASS_PARTIAL` (exit `0`); track guest-side thermal bands (`>= 85.0 C` high, `>= 95.0 C` very high, `80.1..84.9 C` hysteresis hold down to `<= 80.0 C`, retained as `held_*` on stale/missing sensor while firmware retains cooling ownership); flag `fans_zero_hot` only when at least one fan tach is valid and every valid fan reads `0 RPM` at high temp.
12. **FM-12 — Battery alert blind spots and AC-charging deficit drain**: Under-powered adapters can drain battery while `external_power=1` and `charging=1`.
    - *Mitigation*: Track peak charge percentage while on AC+charging and raise Low (`<= 15%`) / Critical (`<= 5%`) alerts on deficit drain or off-AC discharge, with zero popups, audio, or forced shutdown.
13. **FM-13 — Privacy leaks of addresses, identifiers, paths, or keys**: Emitting `GXP_INFO.chip`/`board`, physical/virtual addresses, device paths, `/out` file paths, host/user/SID/volume/MAC/serial strings, `szCSDVersion`, SMC 4CC keys, or typed keys breaks privacy invariants.
    - *Mitigation*: Emit only fixed ASCII keys, bounded numbers, and enum tokens; import zero identity, registry, or key-capture APIs; assert zero leakage in automated E2E tests.
14. **FM-14 — x64 tray/GUI lifecycle (x64 `NOTIFYICONDATAA`, Explorer restart, sleep/resume, shutdown, concurrency)**: Using the 32-bit `NOTIFYICONDATAA` size fails on x64; Explorer restarts drop tray icons; paired `PBT_APMRESUMEAUTOMATIC` + `PBT_APMRESUMESUSPEND` can double-reset staleness grace; vetoing `WM_POWERBROADCAST` or blocking `WM_ENDSESSION` breaks power/shutdown; GUI single-instance locks must never block `/probe`.
    - *Mitigation*: Use x64 V2 `NOTIFYICONDATAA` (`FIELD_OFFSET(NOTIFYICONDATAA, guidItem) == 504`, 128-char `szTip`, compile-time asserted), re-register on `TaskbarCreated`, pass `WM_POWERBROADCAST` to `DefWindowProcA` with one 10s post-resume grace window per wake, cleanly destroy on `WM_QUERYENDSESSION`/`WM_ENDSESSION`, call `FreeConsole()` only in GUI/tray mode, and scope single-instance `FindWindowA` strictly to GUI/tray mode.
15. **FM-15 — Invalid CLI arguments and output write failures**: Unknown flags, conflicting modes, `/probe /polls:1`, out-of-range `/polls`/`/interval`, overlong `/out` path (`>= 260`), duplicate `/out`, or stdout/file write/flush errors must fail closed cleanly with zero leaked handles (`EXIT_USAGE = 2`, `EXIT_WRITE_ERR = 8`).

## Wire Protocol Dependencies (`../../include/gxp.h`)

All bridge access uses unchanged `GXP_*` symbols from `../../include/gxp.h`:

- `GXP_PATH`: Device path opened strictly with `GENERIC_READ` (`\\.\Glass7` once adapted by the shared header).
- `GXP_IOCTL_INFO` (`GXP_READ(0x804u)`): Zero input, 20-byte `GXP_INFO` output (`version == GXP_VERSION`, `size == 20`, capability flags `GXP_CAP_SMC` and `GXP_CAP_TRACKPAD`; `chip` and `board` are never emitted in reports).
- `GXP_IOCTL_SMC` (`GXP_READ(0x800u)`): Zero input, 32-byte little-endian `G9SM` v1 record:
  - `+0` `u32` magic `0x4D533947` (`"G9SM"`), `+4` `u8` version `1`, `+5` `u8` size `32`, `+6` `u16` valid mask (`0x03FF`, bits `10..15` zero), `+8` `u32` even non-zero seqlock, `+12` `u8` battery% (`0..100`), `+13` `u8` external power (`0..1`), `+14` `u8` charging (`0..1`), `+15` `u8` fan policy (`0..2`), `+16` `i16` SoC temp (`-400..1500` deci-C), `+18` `i16` battery temp (`-400..1000` deci-C), `+20..26` `u16` fan0/fan1 RPM (`0..20000`) and max RPM (`1..20000`), `+28` `u32` reserved (`0`).
- `GXP_IOCTL_TRACKPAD` (`GXP_READ(0x801u)`): Zero input, 16-byte little-endian `G9TP` v1 record:
  - `+0` `u32` magic `0x50543947` (`"G9TP"`), `+4` `u8` version `1`, `+5` `u8` size `16`, `+6` `u16` flags (bit `0` = 3-byte PS/2 fallback enabled, bits `1..15` zero), `+8` `u32` cumulative scroll counter, `+12` `u32` reserved (`0`).

## Usage

Slash (`/probe`, `/out:PATH`, `/?`) and hyphen (`--probe`, `--out=PATH`, `--help`) styles are both accepted (case-insensitive).

```bat
G7SMC.EXE /probe [/polls:N] [/interval:MS] [/out:PATH]
                                        Noninteractive bounded live power & input probe
G7SMC.EXE /tray [/fallback-tray] [/interval:MS]
                                        Start read-only monitor minimized in system tray
G7SMC.EXE /gui [/fallback-tray] [/interval:MS]
                                        Start read-only monitor window + system tray (bare default)
G7SMC.EXE /watch [/polls:N] [/interval:MS]
                                        Live read-only console polling (Ctrl+C to stop)
G7SMC.EXE /version                      Print tool version
G7SMC.EXE /help                         Show usage
```

### Exit Codes

| Code | Token | Meaning |
| --- | --- | --- |
| `0` | `PASS` / `PASS_PARTIAL` | `/probe`: valid, in-range, live advancing `G9SM` power confirmed and output written cleanly (also `/help`, `/version`, clean GUI/tray exit) |
| `2` | `USAGE_ERROR` | Invalid CLI arguments, conflicting modes, `/probe /polls:1`, or out-of-range `/polls`/`/interval`/`/out` |
| `3` | `DRIVER_UNAVAILABLE` | Bridge driver missing, access denied, or open failed |
| `4` | `IOCTL_ERROR` | `GXP_IOCTL_SMC` failed or returned `!= 32` bytes |
| `5` | `INVALID_RECORD` | Invalid `G9SM` header, zero/unstable seqlock, or no live power/thermal/fan fields |
| `6` | `RANGE_ERROR` | One or more valid `G9SM` fields out of accepted range |
| `7` | `STALE` | Valid `G9SM` observed, but sequence did not advance within the bounded window (or unchanged `>= 10s`) |
| `8` | `WRITE_ERROR` | Output stdout or `/out` file write/flush/close failed |
| `10` | `UNSUPPORTED_OS` | Unsupported OS (requires NT 6.0–6.3 Workstation AMD64) |

## Build & Verification

Standard build (once `../../include/gxp.h` is present in Glass7):

```sh
make -C drivers/smc all verify e2e
```

Interim build using a private scratch include directory containing `gxp.h` (matching `GlassXP/include/gxp.h` with `GXP_PATH "\\\\.\\Glass7"`):

```sh
make -C drivers/smc GXP_INC=/path/to/private-inc all verify e2e
```

Write a repeatable JSON verification artifact:

```sh
make -C drivers/smc e2e REPORT=/path/to/smc-verify.json
```

## Qualification Scope

- **Verified locally (cross-build + static PE32+/manifest/disasm audit + host E2E simulation)**: Native AMD64 `PE32+` build, Vista SP2 import allowlist, NT 6.0–6.3 manifest/version resources, zero port I/O, zero BIOS addresses, deterministic dual-build SHA-256, and simulated Vista SP2 / Windows 7 SP1 / Windows 8.1 behavioral E2E across all 15 failure modes.
- **Not verified in this build (requires separate guest/hardware runs)**: Live execution on disposable Windows Vista SP2, Windows 7 SP1, and Windows 8.1 AMD64 guests with the real Glass7 kernel bridge and AuroraCsm firmware.
