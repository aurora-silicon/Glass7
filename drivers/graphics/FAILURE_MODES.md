# Glass7 NT 6.0–6.3 x64 Guest Graphics Failure Modes (Pre-Implementation Analysis)

This document enumerates every concrete failure mode that must be prevented and
verified before implementing or testing the Glass7 shared NT 6.0–6.3 AMD64 guest
graphics path (`drivers/graphics/`, producing `G7GFX.EXE`) targeting **Windows
Vista SP2 (`6.0.6002`)**, **Windows 7 SP1 (`6.1.7601`)**, and **Windows 8.1 (`6.3.9600`)** x64 Workstation under AuroraCsm.

Written before implementation and host end-to-end testing per `AGENTS.md`.

## Architectural Scope & Reference Boundary

Derived from the public AuroraCsm, GlassXP (`drivers/display/`,
`drivers/graphics/`, `drivers/panel/`), Glass9x (`drivers/display/`,
`drivers/graphics/`), and Glass7 (`include/gxp.h`, `include/gxp_os.h`,
`drivers/bridge/bridge.c`, `drivers/bridge/panel_abi.h`) contracts:

- **AuroraCsm emulated guest display (`00:02.0`)**:
  `PCI\VEN_1234&DEV_1111&SUBSYS_11001AF4&REV_02` (PCI class `03/00/00`), VBE 3.0
  Option ROM (`0xC0000`), prefetchable LFB (`16 MiB` baseline, `32 MiB` J516c
  panel overlay), Bochs VBE Dispi ports `0x01CE`/`0x01CF`, host scanout cap
  `4096x2400`, 32-bpp XRGB8888 zero-copy fast path, 16-bpp RGB565 `RenderBuf`
  bounded safely to `<= 1280x1024`.
- **Shared NT 6.0–6.3 guest display reality**:
  - Vista SP2 (6.0) and Windows 7 SP1 (6.1) bind inbox Standard VGA XDDM
    (`vgapnp.sys` / `vga.sys` / `vgasave.sys` + `framebuf.dll`).
  - Windows 8.1 (6.3) removed legacy XDDM (`videoprt.sys`)
    entirely and bind inbox Microsoft Basic Display Driver (`basicdisplay.sys` +
    `basicrender.sys` under WDDM 1.2 `dxgkrnl.sys`) with DWM permanently on.
  - Because no single kernel display miniport interface spans Vista through 8.1
    (XDDM is Vista/7-only; WDDM 1.2 KMDOD is Win8.1-only), the smallest
    independent shared Vista–8.1 x64 graphics path operates cleanly in Win32 user
    mode over each edition's intact inbox display stack without touching raw
    hardware or replacing inbox drivers.
- **Strict AGX acceleration vs guest display separation**:
  - Current Glass7 firmware (`firmware/nt6.patch`) and bridge
    (`drivers/bridge/bridge.c`) deliberately mask off `GXP_CAP_GPU` and return
    `STATUS_NOT_SUPPORTED` for `GXP_IOCTL_GPU`.
  - ARM64 firmware retains sole ownership of Apple AGX, DCP, DART, RTKit, panel
    brightness, and refresh cadence.
  - `G7GFX.EXE` never touches raw I/O ports or physical memory, never fakes any
    GPU identity (e.g., never emits `"Apple M3 Max"` or claims AGX acceleration
    from PCI/board IDs), and never captures or saves raw desktop pixels.

---

## Failure Mode Register

### A. Shared NT 6.0–6.3 Loader, OS Gate & Security Boundary Failures

| ID | Failure mode | Concrete consequence | Prevention & E2E verification |
| --- | --- | --- | --- |
| FM-G01 | Shipping an XDDM (`videoprt.sys`) or WDDM 1.2 KMDOD kernel driver as the shared Vista–8.1 path | XDDM fails to load on Windows 8.1; KMDOD fails to load on Vista/7; inbox recovery risk | Keep this first shared graphics path strictly in Win32 user mode (`G7GFX.EXE`) over intact inbox display stacks; audit inbox recovery files per edition without modifying `%SystemRoot%`. |
| FM-G02 | Windows 8.1 (`6.3`) `GetVersionExA` version-lie or DPI virtualization mismatch | Without `<supportedOS>` GUIDs, Windows 8.1 reports `6.2.9200`; without `<dpiAware>true/pm</dpiAware>`, >100% DPI virtualizes `GetDeviceCaps(HORZRES/VERTRES)` and `GetCursorPos`, breaking live geometry verification | Embed AMD64 `RT_MANIFEST` declaring all four Vista/7/8.1 `<supportedOS>` GUIDs (omitting Win10/11), `asInvoker`, and `<dpiAware>true/pm</dpiAware>`; query `ntdll!RtlGetVersion` first via `include/gxp_os.h`; report `OS_MANIFEST_VERSION_MATCH`; verify `.rsrc` XML in `verify_graphics.py` and test Win8.1 version-lie + 150% DPI in host E2E. |
| FM-G03 | Running on unsupported OS (NT 5.x, Windows 10/11, Windows Server 2008/2012, or non-AMD64) | Invalid display mutations or bridge I/O on unsupported platforms | Gate on `gxp_os_is_supported_nt6(&os)` fail-closed with exit code `10` (`UNSUPPORTED_OS`), zero display changes, and zero bridge open calls; verify all negative OS profiles in host E2E. |
| FM-G04 | Vista SP2 (`NT 6.0`) PE32+ ABI floor regressions (post-Vista imports, CRT/UCRT, delay/ordinal imports, `HIGH_ENTROPY_VA`, missing `.reloc`/`.pdata`, bad checksum, W+X, `__chkstk_ms`) | Binary fails to load on Vista SP2–8.1 or fails `tools/lab/imports.py` | Link freestanding `-nostdlib` PE32+ AMD64 (`console:6.0`, OS `6.0`, `DYNAMIC_BASE \| NX_COMPAT`, `HIGH_ENTROPY_VA` clear, valid DIR64 `.reloc`, `.pdata` UNWIND_INFO v1, exact PE checksum, zero timestamp, zero W+X, all large buffers in static `.bss`); enforce strict Vista SP2 named import allowlist and deterministic dual-build SHA-256 in `verify_graphics.py`. |
| FM-G05 | Ring-3 port I/O (`in`/`out`/`ins`/`outs`), physical BIOS reads (`0x000FD000..0x000FE000`), or cross-repo `GlassXP`/`Glass9x` references | Privileged instruction crash (`#GP`), security violation, or broken standalone build | Zero port I/O, zero direct MMIO/BIOS addresses, and zero `GlassXP`/`Glass9x` build/device paths; enforce via disassembly, raw binary scan, and source audit in `verify_graphics.py`. |

### B. Guest Display Mode Enumeration, Selection, Aperture & Guarded Switching Failures

| ID | Failure mode | Concrete consequence | Prevention & E2E verification |
| --- | --- | --- | --- |
| FM-G06 | Synthetic unenumerated mode, 32-bit byte-size overflow, non-direct-color (`<= 8 bpp`), or AuroraCsm `16-bpp > 1280x1024` `RenderBuf` overrun | Black screen, dropped frames in `CsmVgaPresentIfDirty`, or rejected `ChangeDisplaySettingsExA` | Compute frame bytes in 64-bit math (`uint64_t`), enforce AuroraCsm bounds (`640..4096` x `480..2400`, direct-color `16/24/32 bpp`, `16 bpp <= 1280x1024`, `<= 64 MiB` hard cap, default `exercise` cap `<= 1920x1200` and `<= 16 MiB` baseline LFB), and require exact `EnumDisplaySettingsA` membership + `CDS_TEST` acceptance; verify in host E2E. |
| FM-G07 | Writing untested or unconfirmed mode to registry (`CDS_UPDATEREGISTRY`) | Unusable desktop persisted across reboots | Always run `CDS_TEST` first and apply temporary non-persistent switch (`flags = 0`). Allow `CDS_UPDATEREGISTRY` solely in `test` when BOTH `/persist` is passed AND interactive console user presses `Y` before timeout. `exercise` never passes `CDS_UPDATEREGISTRY` and verifies `ENUM_REGISTRY_SETTINGS` is unchanged; test in host E2E. |
| FM-G08 | Stranded temporary resolution on timeout, cancel, `Ctrl+C`/console close, error, or non-interactive stdin | Guest desktop left stuck in temporary mode | Snapshot `ENUM_CURRENT_SETTINGS` and `ENUM_REGISTRY_SETTINGS` before switching; install `SetConsoleCtrlHandler` emergency auto-revert guard before switching; treat non-interactive stdin, timeout, cancel, geometry mismatch, or probe failure as immediate auto-revert; verify both GDI geometry and `EnumDisplaySettingsA(ENUM_CURRENT_SETTINGS)` return to saved mode; test all revert triggers including `Ctrl+C` in host E2E. |
| FM-G09 | Setting `DM_DISPLAYFREQUENCY` when saved mode reports `dmDisplayFrequency <= 1` (common on `vgapnp`/`vgasave`/`basicdisplay`) | Restore `ChangeDisplaySettingsExA` returns `DISP_CHANGE_BADMODE`, stranding desktop | Set `DM_DISPLAYFREQUENCY` only when `> 1`; if restore fails, retry without `DM_DISPLAYFREQUENCY`, then fall back to `ChangeDisplaySettingsExA(devName, NULL, NULL, 0, NULL)` when saved mode matches `regBefore`; test in host E2E. |
| FM-G10 | Live display mutation during Safe Mode (`SM_CLEANBOOT != 0`) or unnoticed missing inbox recovery files | Broken Safe Mode recovery or misleading health status | Detect `SM_CLEANBOOT != 0` and refuse live switches (`test` without `/dryrun`, `exercise`) unless `/allow-safemode` is explicitly passed; inspect edition-appropriate inbox recovery files read-only (`vga.sys` + `vgapnp.sys` + `framebuf.dll` on NT 6.0–6.1; `basicdisplay.sys` + `basicrender.sys` on NT 6.2–6.3); test both Safe Mode refusal and opt-in in host E2E. |

### C. DWM-Safe Query/Readback & No-Raw-Capture Failures

| ID | Failure mode | Concrete consequence | Prevention & E2E verification |
| --- | --- | --- | --- |
| FM-G11 | Direct `GetDC(NULL)` `SetPixel`/`GetPixel` failing under always-on Windows 8.1 DWM or reading user desktop contents | Flaky readback failures on Windows 8.1 and violation of the no-raw-capture rule | Render and read back 5 RGB565-safe test points (`(1,1)`, `(w-2,1)`, `(1,h-2)`, `(w-2,h-2)`, `(w/2,h/2)`) strictly inside our own temporary topmost, no-activate `WS_POPUP` probe window covering `(0, 0, liveW, liveH)` after painting our own solid dark background and calling `GdiFlush()`. Verify exact `GetWindowRect`/`GetClientRect` dimensions and transition from background (exact on 24/32 bpp, `<= 8`/channel quantized on 16 bpp), then immediately destroy the window. Never call `GetPixel` on `GetDC(NULL)` and never save pixel buffers; assert zero desktop-DC `GetPixel` calls in host E2E. |
| FM-G12 | Cursor bounds probe failing without a mouse or leaving cursor displaced | False failures in headless runs or shifted user pointer | Skip cursor move cleanly (`SKIPPED_NO_MOUSE`) when `GetSystemMetrics(SM_MOUSEPRESENT) == 0`; always save and restore original cursor coordinates; verify in host E2E. |
| FM-G13 | Wrong candidate ranking, aborted `CDS_TEST` chain, or unbounded hold in `exercise` | Suboptimal resolution tested, premature failure when top candidate fails `CDS_TEST`, or wraparound/hang during hold | Deduplicate and insertion-sort bounded direct-color candidates by `(bpp DESC, 1728x1117 pref, area DESC, width DESC, 60Hz pref)`, step through `CDS_TEST` until one succeeds, bound `/hold:MS` to `0..10000` ms using 64-bit `GetTickCount64()`, re-check geometry post-hold for drift, and return distinct numeric exit codes (`0`, `10..70`); test in host E2E. |

### D. AGX Separation, Zero Fake GPU Identity & Privacy Failures

| ID | Failure mode | Concrete consequence | Prevention & E2E verification |
| --- | --- | --- | --- |
| FM-G14 | Conflating guest display with AGX acceleration, faking GPU identity (`"Apple M3 Max"`), or blocking display commands when `\\.\Glass7` is absent/inaccessible | Dishonest acceleration claims or broken display control on non-elevated/offline guests | Separate `AGX_*` and `PANEL_*` read-only bridge telemetry from guest display functions. Open `\\.\Glass7` strictly `GENERIC_READ` (zero input bytes, immediate `CloseHandle`), never write `GXP_IOCTL_GPU` or `GXP_IOCTL_PANEL_STEP`, always report `AGX_ACCEL_STATE=UNAVAILABLE`, `AGX_GPU_IDENTITY=NONE`, `AGX_RENDER_PATH=GUEST_DISPLAY_ONLY` (even if a future bridge sets `GXP_CAP_GPU`), fail closed on `agx /require-accel`, and allow display commands to succeed when the bridge is absent or `ERROR_ACCESS_DENIED`; test all bridge states in host E2E. |
| FM-G15 | Privacy/identifier leakage, buffer truncation, bad CLI arguments, or file write failures | Leaks of `chip`/`board`, device/registry/`/out` paths, machine/user strings, or silently truncated reports | Emit strictly fixed ASCII `KEY=VALUE` lines with bounded integers and closed enum tokens; reject unknown/conflicting/out-of-range CLI arguments (`exit 2`); fail closed (`exit 2`) on report buffer overflow or stdout/`/out` write/flush errors; assert zero leakage of poison chip/board/registry/path/CSD strings in host E2E. |

---

## End-to-End Verification Plan

1. **Cross-build & Static PE32+ Audit (`make -C drivers/graphics verify`)**:
   - Cross-compile `../../build/x64/G7GFX.EXE` with `x86_64-w64-mingw32-gcc` (`-nostdlib`, `subsystem console:6.0`, OS `6.0`, embedded `RT_MANIFEST` + `VS_VERSION_INFO`).
   - Run `verify_graphics.py` to validate PE32+ headers, exact PE checksum, `.reloc` DIR64, `.pdata` UNWIND_INFO v1, `.rsrc` Vista–8.1 manifest XML + version info, strict Vista SP2 named import allowlist, zero Ring-3 port I/O, zero BIOS addresses, zero `GlassXP`/`Glass9x` references, zero fake GPU identity strings in binary, and deterministic dual-build SHA-256.
2. **Host-Emulated End-to-End Suite (`make -C drivers/graphics e2e`)**:
   - Compile and run `e2e_host_test.c` directly against unmodified `g7gfx.c` (with ASan + UBSan where supported) simulating the three supported editions and an NT 6.2 compatibility response (Vista SP2, Windows 7 SP1 at 150% DPI, Windows 8.1 with DWM and version reporting checks), negative OS rejections, Safe Mode refusal/override, mode enumeration/ranking/aperture clamping, `/dryrun`, temporary switch + DWM-safe 5-point probe + cursor probe + timeout/cancel/`Ctrl+C`/error auto-revert, interactive `/persist` vs non-interactive refusal, `dmDisplayFrequency <= 1` restore fallback, `exercise` end-to-end flow + hold drift + persistence guard, `agx` bridge/panel separation + `/require-accel` fail-closed + zero fake identity, and privacy/zero-raw-capture invariants.
   - Emit verifiable, repeatable JSON artifacts under `../../build/test/graphics/` distinguishing cross-build, host emulation, and unverified on-device guest runs.
3. **On-Device Guest Runs (Not Executed Here)**:
   - Document exact build and disposable-disk staging steps in `README.md` for Vista SP2, Windows 7 SP1, and Windows 8.1 x64.
