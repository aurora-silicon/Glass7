# Live Windows 7 diagnostics

The disposable driver package includes D3DCHECK.EXE. It streams one line
per step to COM1 so the last successful API call survives a process crash
or a watchdog timeout. The separate G7D3D probe verifies a different
pattern and the programmable pipeline. G7GLASS checks whether changing
the background actually changes the pixels behind a glass frame.

The Glass7 UMD uses software rasterization. A passing draw returns
`d3d9=1` and `d3d9ex=1` but leaves the hardware indicators
`d3d9_real` and `d3d9ex_real` at zero. Inspect the driver name, LUID
and HRESULTs as well as the pixel counts. The default exit code requires
hardware. Use `--allow-sw` for software diagnostics and the package's
`receipt.py --require-d3d` for both APIs on the WDDM adapter. The package
allows 15 seconds for this probe. A completed software run can report
`end rc=1`. A timeout or exception invalidates the Direct3D result even
if the separate G7D3D program passes.

## Failure modes (documented before code)

| Failure mode | How it manifests | Handling in `d3dcheck.c` |
| --- | --- | --- |
| Missing CRT/UCRT or optional DLL static import | MinGW-w64 GCC defaults to UCRT (`api-ms-win-crt-*.dll`), failing launch on offline Win7 SP1 x64 (`0xC0000135`); static links to `d3d9.dll`/`dwmapi.dll`/`dxgi.dll` prevent reporting when a DLL is missing. | Compile freestanding (`-ffreestanding -fno-builtin -nostdlib -Wl,--entry,entry`) with static imports strictly limited to inbox `KERNEL32.dll`, `USER32.dll`, `GDI32.dll`. Load `ntdll.dll`, `D3DKMT*`, `dxgi.dll` (from `%SystemRoot%\System32`), `uxtheme.dll`, `dwmapi.dll`, and `d3d9.dll` dynamically and log exact errors. |
| Implicit `___chkstk_ms`, `memset`, or `memcpy` calls | Large stack frames or struct assignments break `-nostdlib` linking or corrupt the stack. | Place all large buffers and Win32/D3D structs in static `.bss`; use `volatile`-guarded `zero_bytes`/`copy_bytes` helpers; build with `-fno-tree-loop-distribute-patterns -fno-stack-protector`. |
| GUI interruption, focus theft, or modal WER/loader popups | `SW_SHOW`/`SW_SHOWNORMAL`/`WS_EX_TOPMOST` steals focus; a broken UMD triggers a modal DLL error box or Windows Error Reporting dialog that hangs unattended runs. | Call `SetErrorMode(SEM_FAILCRITICALERRORS \| SEM_NOGPFAULTERRORBOX \| SEM_NOOPENFILEERRORBOX)` first, install `SetUnhandledExceptionFilter` to emit `D3DCHECK exception ...` and exit immediately, create windows with `WS_EX_NOACTIVATE`, and show them only with `SW_SHOWNOACTIVATE`. Never call `MessageBox` or `SetForegroundWindow`. |
| Non-interactive session, Winlogon desktop, RDP, or Safe Mode | Running from Session 0, before Explorer takes the interactive desktop, over RDP, or in Safe Mode invalidates D3DKMT/DWM/D3D9 results. | Check `RtlGetVersion` (NT 6.x) + `GetNativeSystemInfo` (AMD64), `SM_REMOTESESSION`, `SM_CLEANBOOT`, `OpenInputDesktop` compared against `GetThreadDesktop`, and primary display enumeration skipping mirror drivers. |
| Virtual-desktop HDC open mismatch in D3DKMT | `D3DKMTOpenAdapterFromHdc(CreateDCW(L"DISPLAY", NULL, ...))` can fail or target the wrong adapter. | Open the active primary display first via `D3DKMTOpenAdapterFromGdiDisplayName`; fall back only to a single-monitor `CreateDCW(L"DISPLAY", primary_dev, ...)` HDC. Verify struct layouts with compile-time assertions. |
| App-local `d3d9.dll` shim or software renderer impersonating WDDM HAL | SwiftShader, WineD3D, or WARP (`0x1414:0x008C`) can pass `CreateDevice(D3DDEVTYPE_HAL)` or `Direct3DCreate9Ex` on XDDM or CPU. | Classify `d3d9.dll` origin (`system` vs `applocal` vs `other`), check `D3DKMT` + System32 `dxgi.dll` + `D3DADAPTER_IDENTIFIER9` PCI IDs/driver/description/software-token scan, require `D3DDEVCAPS_HWRASTERIZATION`, and verify `D3D9Ex` `GetAdapterLUID` matches D3DKMT `AdapterLuid`. Never fall back to `D3DDEVTYPE_REF` or `D3DDEVTYPE_SW`. Keep `d3d9`/`d3d9ex` (any HAL) distinct from `d3d9_real`/`d3d9ex_real` (system WDDM non-SW HAL). |
| Stub `S_OK`, no-op Clear/Draw, bbox fill, R/B swap, or stale backbuffer | A stub UMD can return `S_OK` without drawing; BGRA/RGBA swaps invert red/blue; a broken rasterizer can fill the bounding box or leave the previous frame intact. | Use asymmetric colors (`R != G != B`) and two distinct clockwise screen-space triangles: D3D9 clears to `0x102030` and draws upper-right (`y < x`) in `0xE03020`; D3D9Ex clears to `0x182838` and draws lower-left (`y > x`) in `0xE0A020`. Read back 4 points (outside bbox, 2 interior points >= 12 px from edges, 1 point inside bbox but outside hypotenuse) via `GetRenderTargetData` BEFORE `Present`/`PresentEx`, logging sampled hex RGB values and exact per-stage HRESULTs. Even if `DrawPrimitiveUP` fails, still attempt readback to separate Clear vs Draw failures. |
| Unattempted status mistaken for `S_OK` | Zero-initialized `HRESULT`/`NTSTATUS` fields print `0x00000000` (`S_OK` / `STATUS_SUCCESS`) even when skipped. | Initialize every `*_hr` and `*_nt` field to `0xFFFFFFFF` and overwrite it only when the API is actually invoked. |
| Aero Basic or opaque DWM mistaken for Aero Glass, or post-Present DWM crash | `aero.msstyles` works without DWM; DWM can run opaque (`opq=1`); a driver reset during `Present` can silently disable DWM; an overlapping window can occlude a glass check. | Check UxTheme (`aero.msstyles`), DWM composition, NC rendering, extended/caption bounds, colorization + `opq`, and timing/`DwmFlush` separately. When `en=1 && opq=0 && theme_active=1`, run a bounded non-activating two-window extended-frame glass check verifying `WindowFromPoint == front` (reporting `occ=1` if covered, never capturing desktop content) and Red->Blue->Red delta > 8. Re-query `DwmIsCompositionEnabled` after D3D9/9Ex Present (`dwm_post`). |
| Mid-run crash, COM1 buffer overflow, or hung driver call | Buffered output loses every HRESULT on crash/hang; oversized logs overrun serial buffers; deadlocked UMD calls stall automated E2E runs. | Write and flush each line immediately as each step completes; enforce a hard 4,096-byte output cap (`<= 180` chars/line); run a `KERNEL32` watchdog thread (default 8,000 ms, bounded 1,000–15,000 ms by default, up to 90,000 ms for the queue workload) that logs `D3DCHECK timeout` with the active step name and terminates cleanly. |
| Unintended system modification or private data leakage | Changing DWM/display/registry state contaminates the guest; emitting file paths, LUIDs, usernames, or desktop pixels leaks identifiers. | Keep the default probe read-only. Only the explicit lab flag may request composition. Sanitize driver names, compare LUIDs in memory and sample only our own windows. |

## Build (macOS host via MinGW-w64)

Build into a private temporary directory outside the repository so generated
binaries remain local and the source tree stays clean. Avoid naming the binary
with UAC installer-detection words (`setup`, `install`, `update`, `patch`).

```sh
OUT="$(mktemp -d "${TMPDIR:-/tmp}/g7-d3dcheck.XXXXXX")/d3dcheck.exe"
x86_64-w64-mingw32-gcc \
  -std=c99 -Os -Wall -Wextra -Werror -Wpedantic -Wshadow \
  -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
  -fno-tree-loop-distribute-patterns \
  -DWINVER=0x0601 -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN \
  drivers/graphics/wddm/d3dcheck.c -o "$OUT" \
  -nostdlib -s \
  -Wl,--entry,entry \
  -Wl,--subsystem,console:6.0 \
  -Wl,--major-os-version,6,--minor-os-version,0 \
  -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
  -Wl,--no-insert-timestamp \
  -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section \
  -lkernel32 -luser32 -lgdi32
```

Verify PE headers and static imports:

```sh
x86_64-w64-mingw32-objdump -p "$OUT" | grep -E 'Subsystem|Major|Minor|DLL Name|DllCharacteristics'
```

Expected static imports: strictly `GDI32.dll`, `KERNEL32.dll`, `USER32.dll`
(zero CRT/UCRT/D3D9/DWM/DXGI static imports).

## Usage on a disposable Windows 7 x64 desktop

```bat
d3dcheck.exe >\\.\COM1
REM Or capture to a local file first, then forward to COM1:
d3dcheck.exe >d3dcheck.txt
set "rc=%errorlevel%"
type d3dcheck.txt >\\.\COM1
```

Optional CLI flags (accept `--flag` or `/flag`, case-insensitive):

| Flag | Effect |
| --- | --- |
| `--request-composition` | If DWM reports composition off, request it via DwmEnableComposition and log `request_hr`. Only the opt-in PS20 lab media uses this option. Measure composition separately. |
| `--require-aero` | Require `dwm=1`, `glass_cfg=1`, `glass_live=1`, and `dwm_post stable=1` for exit code `0`. |
| `--require-hw-vp` | Require hardware vertex processing (`vp=hw`) on both D3D9 and D3D9Ex for exit code `0`. |
| `--allow-sw` | Allow non-WDDM / app-local / software-fallback `d3d9=1` to exit `0` (for software-DLL diagnostics). |
| `--no-glass` | Skip the live two-window glass transparency check (read-only DWM/UxTheme queries still run). |
| `--queue-stress` | Exercise two and eight texture inputs, packed vertex inputs, linear stretch, and the 2,048-triangle grid on the Ex device. Pair with [receipt verification](MULTITEXTURE.md). |
| `--timeout:<ms>` / `--timeout=<ms>` | Override watchdog runtime budget (`1000..15000` ms, up to `90000` with `--queue-stress`, default `8000` ms). |

### Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Completed (`complete=1`), local desktop valid, real system WDDM D3D9 + D3D9Ex HAL verified (`d3d9_real=1` and `d3d9ex_real=1`, or `d3d9=1` under `--allow-sw`), and all requested `--require-*` gates passed. |
| `1` | Completed cleanly (`complete=1`) with all incremental HRESULTs logged, but the required D3D9/9Ex HAL or `--require-*` gate was not satisfied (expected on XDDM or stub `g7umd.dll`). |
| `2` | Invalid CLI arguments or stdout write / output-budget failure. |
| `3` | Unsupported OS or architecture (requires Windows NT 6.0–6.3 AMD64). |
| `4` | Probe window creation or client-area sizing failed. |
| `5` | Unhandled user-mode exception caught during probing (`D3DCHECK exception ...` emitted). |
| `6` | Watchdog runtime budget exceeded (`D3DCHECK timeout ...` emitted). |

## Machine-readable stdout protocol

Every emitted line is strictly printable ASCII, terminated by `\r\n`,
`<= 180` bytes per line, total output strictly capped at `<= 4096` bytes
(the PS20 composition run uses about 2,900 bytes). Each line is flushed
immediately upon step completion so partial runs preserve all prior results.

Grammar:

```text
D3DCHECK <tag> <key>=<value>[ <key>=<value>...]
```

* Every `*_hr` and `*_nt` value is 8-digit uppercase hex `0xXXXXXXXX`.
  `0xFFFFFFFF` means the call was not attempted; `0x00000000` means `S_OK` /
  `STATUS_SUCCESS`.
* Every sanitized string (`umd9`, `drv`, `desc`) contains only
  `[A-Za-z0-9._-]` (no spaces, no paths) or `none`.

### Emitted records (in execution order)

1. `begin`: `ver=1 budget_ms=<u32>`
2. `env`: `os=<maj>.<min>.<bld> sp=<u32> arch=<64|0> rdp=<0|1> safe=<u32> desk=<0|1> disp=<w>x<h>x<bpp>@<hz> flg=0x<hex>`
   * On Windows 7, `--request-composition` adds `dwm_display`. It repeats
     enumeration with the SP1 compositor's flags. `matched=1` and `flags`
     describe the same primary adapter. `matched=0` means the alternate
     enumeration failed or named a different display.
3. `kmt`: `api=<0|1> via=<0|1|2> open_nt=0x<hex> ok=<0|1> ver_nt=0x<hex> wddm=<u32> pci=0x<hex> vram_mb=<i32> umd_mask=<u32> umd9=<name>`
   * `via`: `0`=failed, `1`=`D3DKMTOpenAdapterFromGdiDisplayName`, `2`=`D3DKMTOpenAdapterFromHdc`
   * `wddm`: `1000`=WDDM 1.0, `1102`=1.1 prerelease, `1105`=1.1 release, `1200`=1.2
   * `umd_mask`: bit0=DX9, bit1=DX10, bit2=DX11
   * With `--request-composition`, a matching DXGI adapter also gets a
     `d3d10_1` line before the DXGI summary. `fl91_hr` records the result of
     creating a BGRA-capable device at feature level 9_1. `level` is zero
     if no device was returned. This is an independent compatibility
     probe and does not establish why DWM did or did not start.
   * On Windows 7, `dwm_device` records the SP1 compositor's device flags
     and the HRESULTs from hardware device creation at feature levels
     10_1, 10_0, 9_3, 9_2 and 9_1. `level` identifies the first returned
     device. A zero level means none was returned. Lower levels after
     success stay at `0xFFFFFFFF`. This diagnostic never falls back to
     WARP or changes the composition verdict.
4. `dxgi`: `dll=<0|1> fac_hr=0x<hex> n=<u32> vid=0x<hex4> did=0x<hex4> vram_mb=<u32> luid_match=<0|1>`
5. `wnd`: `ok=<0|1> client=<w>x<h> frame=<w>x<h> dpi=<0|1>`
6. `theme`: `dll=<0|1> active=<0|1> app=<0|1> name_hr=0x<hex> aero=<0|1>`
7. `dwm`: `dll=<0|1> [request_hr=0x<hex>] en_hr=0x<hex> en=<0|1> nc_hr=0x<hex> nc=<0|1> ext_hr=0x<hex> ext=<w>x<h> cap_hr=0x<hex> cap=<w>x<h>`
8. `dwm_col`: `col_hr=0x<hex> argb=0x<hex> opq=<0|1> tim_hr=0x<hex> hz=<u32> comp_hz=<u32> dref=<u64> comp_ok=<0|1>`
9. `glass`: `run=<0|1> ext_hr=0x<hex> occ=<0|1> dr=<i32> db=<i32> dr2=<i32> db2=<i32> ok=<0|1>`
10. `d3d9_dll`: `ok=<0|1> err=0x<hex> origin=<system|applocal|other|missing> has9=<0|1> has9ex=<0|1>`
11. `d3d9_id`: `obj=<0|1> n=<u32> mode_hr=0x<hex> mode=<w>x<h> fmt=<u32> id_hr=0x<hex> vid=0x<hex4> did=0x<hex4> sub=0x<hex> rev=0x<hex2>`
12. `d3d9_drv`: `ver=0x<hi>.0x<lo> sw=<0|1> drv=<name> desc=<token>`
13. `d3d9_caps`: `chk_hr=0x<hex> caps_hr=0x<hex> devcaps=0x<hex> hwrast=<0|1> hwtnl=<0|1> vs=<maj>.<min> ps=<maj>.<min> tex=<w>x<h> rts=<u32>`
    * With `--request-composition`, a successful adapter caps query adds
      `d3d9_limits`. It reports texture blend stages, simultaneous textures,
      volume extent, maximum anisotropy and the depth comparison and stencil
      masks before software vertex processing. Use it to investigate
      feature-level failures. These six fields alone cannot qualify 9_1.
14. `d3d9_dev`: `hw_hr=0x<hex> sw_hr=0x<hex> ok=<0|1> vp=<hw|sw|none>`
15. `d3d9_draw`: `clr_hr=0x<hex> beg_hr=0x<hex> fvf_hr=0x<hex> draw_hr=0x<hex> end_hr=0x<hex>`
16. `d3d9_rb`: `bb_hr=0x<hex> surf_hr=0x<hex> rtd_hr=0x<hex> lock_hr=0x<hex> fmt=<u32>`
17. `d3d9_px`: `bg=0x<rgb6> tri=0x<rgb6> tri2=0x<rgb6> ext=0x<rgb6> clr_ok=<0|1> tri_ok=<0|1> match=<0..4>/4 pres_hr=0x<hex> ok=<0|1>`
18. `d3d9ex_id`: `obj_hr=0x<hex> ok=<0|1> n=<u32> luid_hr=0x<hex> luid_nz=<0|1> luid_match=<0|1> mode_hr=0x<hex>`
19. `d3d9ex_dev`: `hw_hr=0x<hex> sw_hr=0x<hex> ok=<0|1> vp=<hw|sw|none> state_hr=0x<hex>`
20. `d3d9ex_draw`: `clr_hr=0x<hex> beg_hr=0x<hex> fvf_hr=0x<hex> draw_hr=0x<hex> end_hr=0x<hex>`
21. `d3d9ex_rb`: `bb_hr=0x<hex> surf_hr=0x<hex> rtd_hr=0x<hex> lock_hr=0x<hex> fmt=<u32>`
22. `d3d9ex_px`: `bg=0x<rgb6> tri=0x<rgb6> tri2=0x<rgb6> ext=0x<rgb6> clr_ok=<0|1> tri_ok=<0|1> match=<0..4>/4 pres_hr=0x<hex> ok=<0|1>`
23. `dwm_post`: `en_hr=0x<hex> en=<0|1> stable=<0|1>`
24. `summary`: `wddm=<0|1> d3d9=<0|1> d3d9_real=<0|1> d3d9ex=<0|1> d3d9ex_real=<0|1> dwm=<0|1> glass_cfg=<0|1> glass_live=<0|1> tier=<0..4> ms=<u32>`
25. `end`: `rc=<u32> bytes=<u32> complete=1` (`bytes` is total stdout bytes emitted prior to `end`)

Abnormal termination records (emitted immediately before exit on crash/hang):

* `D3DCHECK exception code=0x<hex> step=<step>` (exit code `5`)
* `D3DCHECK timeout ms=<u32> step=<step>` (exit code `6`)

### Honest capability tiers (`summary tier=`)

| Tier | Criteria |
| --- | --- |
| `0` | Window/session setup failed (`wnd ok=0` or unsupported OS). |
| `1` | Local desktop OK, no passing D3D9 HAL (`d3d9=0`; e.g., XDDM or stub `g7umd.dll`). |
| `2` | D3D9 HAL draw+readback+Present OK (`d3d9=1`), without real system WDDM + D3D9Ex (`d3d9_real=0` or `d3d9ex_real=0`; e.g., app-local software DLL). |
| `3` | Real system WDDM D3D9 HAL and D3D9Ex HAL both verified (`d3d9_real=1`, `d3d9ex_real=1`, `wddm=1`, `luid_match=1`), without full verified Aero Glass. |
| `4` | Tier 3 plus DWM composition active and stable after Present (`dwm=1`, `stable=1`), Aero theme active and non-opaque (`glass_cfg=1`), and live glass transparency verified (`glass_live=1`). |
