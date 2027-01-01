# Glass7 Shared NT 6.0–6.3 x64 Guest Graphics Path (`G7GFX.EXE`)

Single freestanding AMD64 (`PE32+`) guest display and graphics boundary utility
shared across **Windows Vista SP2 (`6.0.6002`)**, **Windows 7 SP1 (`6.1.7601`)**,
and **Windows 8.1 (`6.3.9600`)** x64 Workstation
running under AuroraCsm on Apple silicon.

See [FAILURE_MODES.md](FAILURE_MODES.md) for the pre-implementation failure
register (`FM-G01`–`FM-G15`).

The [opt-in Windows 7 XDDM package](vbe/qualification.md) adds a native
x64 video miniport and GDI display DLL for the emulated PCI adapter.
G7GFX reports their combined identity as GLASS7_VBE_XDDM. The default
cross-version bundle continues to use each system's inbox display stack.

## Architectural Separation (Guest Display vs. AGX Acceleration)

- **Shared Win32 guest display path**
  - AuroraCsm presents `PCI\VEN_1234&DEV_1111` (PCI class `03/00/00`) with a
    VBE 3.0 Option ROM (`16 MiB` LFB in the tested Glass7 overlay,
    `4096x2400` scanout ceiling, zero-copy 32-bpp XRGB8888, and
    16-bpp RGB565 `RenderBuf` bounded safely to `<= 1280x1024`).
  - By default Vista SP2 and Windows 7 SP1 bind inbox Standard VGA XDDM
    (`vgapnp.sys` / `vga.sys` + `framebuf.dll`). Windows 8.1
    uses the inbox Microsoft
    Basic Display Driver (`basicdisplay.sys` + `basicrender.sys` under WDDM 1.2
    with always-on DWM).
  - Because XDDM cannot load on Windows 8.1 and WDDM 1.2 KMDOD does not exist
    on Vista/7, operating cleanly through Win32 Display/GDI APIs on top of each
    edition's untouched inbox display stack provides one shared, verifiable
    Vista–8.1 x64 path for high-resolution mode enumeration, `CDS_TEST`
    validation, guarded temporary switching with auto-revert, and DWM-safe
    query/readback without modifying `%SystemRoot%` or risking Safe Mode
    recovery.
- **Strict AGX hardware acceleration separation (zero fake GPU identity)**:
  - Current Glass7 firmware (`firmware/nt6.patch`) and kernel bridge
    (`drivers/bridge/bridge.c`) deliberately mask off `GXP_CAP_GPU` and return
    `STATUS_NOT_SUPPORTED` for `GXP_IOCTL_GPU`.
  - `G7GFX.EXE` probes `\\.\Glass7` strictly read-only (`GENERIC_READ`, zero
    input bytes, immediate `CloseHandle`) via `GXP_IOCTL_INFO` and
    `GXP_IOCTL_PANEL_STATUS` (never calling `GXP_IOCTL_GPU` or
    `GXP_IOCTL_PANEL_STEP`), keeps all `AGX_*` and `PANEL_*` telemetry strictly
    separated from guest display commands, always reports
    `AGX_ACCEL_STATE=UNAVAILABLE`, `AGX_GPU_IDENTITY=NONE`, and
    `AGX_RENDER_PATH=GUEST_DISPLAY_ONLY`, and fails closed on
    `agx /require-accel`.
  - Guest display commands still work cleanly when `\\.\Glass7` is absent or
    inaccessible (`ERROR_ACCESS_DENIED`).
- **Safety, Privacy & No Raw Captures**:
  - Zero Ring-3 port I/O, zero direct BIOS/physical memory reads, zero CRT.
  - Surface write/readback verification runs strictly inside a temporary
    topmost, no-activate `WS_POPUP` probe window painted with our own known
    background and 5 RGB565-safe test points (`(1,1)`, `(w-2,1)`, `(1,h-2)`,
    `(w-2,h-2)`, `(w/2,h/2)`), followed by `GdiFlush()`, geometry/pixel
    verification, and immediate `DestroyWindow`. It never calls `GetPixel` on
    the desktop screen DC (`GetDC(NULL)`) and never captures or writes raw
    pixel buffers.
  - During logon the taskbar can cover the lower corners after Explorer
    starts. A clipped window can pass the two top samples and then fail
    at the lower left. Before painting, require four consecutive
    visibility and window ownership checks at all five points, spaced
    100 ms apart. Fail if the window stays clipped. Never retry a
    failed color check or reduce the number of samples.
  - Outputs fixed ASCII `KEY=VALUE` lines with bounded integers and closed enum
    tokens only (never emitting `chip`/`board`, device/registry/`/out` paths,
    hostnames, usernames, or `szCSDVersion` text).
  - Embedded AMD64 `RT_MANIFEST` declares all four NT 6.0–6.3 `<supportedOS>`
    compatibility GUIDs, `asInvoker`, and `<dpiAware>true/pm</dpiAware>`
    for [per-monitor DPI awareness](https://learn.microsoft.com/en-us/windows/win32/sbscs/application-manifests)
    on Windows 8.1 and system DPI awareness on Vista and 7. In the 8.1 test
    the system-aware build saw 1280×800 after switching to 1920×1200.
    The per-monitor build read back the physical dimensions and restored
    the previous mode.

## Usage

Both `/flag` and `--flag` styles are accepted (case-insensitive):

```bat
REM Read-only audit: OS, inbox display stack, recovery files, mode summary, AGX/panel boundary
G7GFX.EXE status [/out:C:\Glass7\GFX_STATUS.TXT]

REM Enumerate active driver modes with AuroraCsm 16 MiB / 32 MiB aperture classification
G7GFX.EXE modes [/out:C:\Glass7\GFX_MODES.TXT]

REM Dry-run CDS_TEST check without altering the screen
G7GFX.EXE test 1728 1117 32 /dryrun

REM Guarded temporary switch with DWM-safe 5-point surface + cursor probe & auto-revert
G7GFX.EXE test 1728 1117 32 /probe /timeout:15 [/out:C:\Glass7\GFX_TEST.TXT]

REM Explicit opt-in persistence (commits CDS_UPDATEREGISTRY ONLY if interactive user presses Y)
G7GFX.EXE test 1728 1117 32 /probe /persist /timeout:15

REM Bounded noninteractive E2E display exercise: ranks direct-color high-res modes (preferring
REM 1728x1117x32 or highest <= 1920x1200 within 16 MiB), runs CDS_TEST, switches temporarily,
REM verifies GDI/SystemMetrics/EnumDisplaySettings + 5-point probe window readback, holds for
REM /hold:MS (default 3000 ms), restores original mode, and asserts zero registry persistence
G7GFX.EXE exercise [/hold:3000] [/max-w:1920] [/max-h:1200] [/out:C:\Glass7\GFX_EX.TXT]

REM Dedicated read-only AGX acceleration & DCP panel boundary audit (fails closed with /require-accel)
G7GFX.EXE agx [/require-accel] [/out:C:\Glass7\GFX_AGX.TXT]
```

Mutating display commands (`test`, `exercise`) refuse in Safe Mode unless
`/allow-safemode` is explicitly passed.

### Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | Pass (clean read-only query, dry-run pass, confirmed/reverted test, or complete `exercise` round-trip) |
| `1` | Refused or failed (`status` failed, `test` rejected/reverted on error, or `agx /require-accel` with AGX unavailable) |
| `2` | Usage error (bad/conflicting/out-of-range CLI arguments) or stdout/`/out` write failure |
| `10` | Unsupported OS (requires NT 6.0–6.3 AMD64 Workstation) |
| `11`–`70` | Specific `exercise` failure stage (see `g7gfx_abi.h`: `11` Safe Mode, `12` no primary, `13` inbox recovery missing, `14` query current, `15`/`16` no suitable/direct-color mode, `20`–`22` `CDS_TEST`/switch error, `30`–`33` live geometry mismatch, `40`–`44` probe window/readback error, `50` hold drift, `60`–`63` restore/persistence failure, `70` error + revert failed) |

## Build & Host Verification

Requires GNU Make, Python 3.10+, `x86_64-w64-mingw32-gcc`,
`x86_64-w64-mingw32-windres`, `x86_64-w64-mingw32-objdump`, and a host C
compiler (`cc`):

```sh
# Build ../../build/x64/G7GFX.EXE
make -C drivers/graphics all

# Static PE32+ / Vista SP2 import allowlist / manifest / disasm / determinism audit
make -C drivers/graphics verify

# Full verification: static audit + ASan/UBSan host E2E behavioral suite
make -C drivers/graphics e2e
```

Outputs:

- `../../build/x64/G7GFX.EXE` — shared NT 6.0–6.3 AMD64 executable
- `../../build/test/graphics/pe-verify-report.json` — repeatable static PE32+
  and determinism verification report
- `../../build/test/graphics/e2e-host-report.json` — repeatable host-emulated
  end-to-end behavioral verification report

For an isolated build outside the repository `build/` directory:

```sh
make -C drivers/graphics OUT=/path/to/private/G7GFX.EXE TEST_DIR=/path/to/private/test e2e
```

## Disposable Guest Staging Steps (Vista SP2 / 7 SP1 / 8.1 x64)

`G7GFX.EXE` is a user-mode utility (`asInvoker`, no kernel driver signing
required). Stage it only into a **disposable copy** of a powered-off NT 6.0–6.3
x64 disk image with physical storage disabled:

1. Build `G7GFX.EXE` cleanly:
   ```sh
   make -C drivers/graphics all e2e
   ```
2. Assemble a private staging folder outside Git (e.g. `$LAB/gfx-stage/` with
   mode `0700`) containing `build/x64/G7GFX.EXE` and a `RUN.CMD` (or place
   `G7GFX.EXE` alongside your existing disposable `G7LAB` payload):
   ```bat
   @echo off
   setlocal EnableExtensions
   cd /d "%~dp0G7GFX" || exit /b 64
   G7GFX.EXE status /out:STATUS.TXT
   G7GFX.EXE modes /out:MODES.TXT
   G7GFX.EXE agx /out:AGX.TXT
   G7GFX.EXE exercise /hold:3000 /out:EXERCISE.TXT
   exit /b %errorlevel%
   ```
3. Inject into a fresh private copy of the powered-off guest disk using
   Glass7's pure-userspace offline NTFS staging tool (never modifying the seed
   image):
   ```sh
   python3 tools/stage/stage.py \
     --backend "$G7NTFS" \
     --source "$SEED_RAW" \
     --output "$LAB/guest-gfx.raw" \
     --run-cmd "$LAB/gfx-stage/RUN.CMD" \
     --drivers-dir "$LAB/gfx-stage/G7GFX" \
     --drivers-subdir G7GFX \
     --receipt "$LAB/gfx-stage-receipt.json" \
     --require-windows
   ```
4. For optional manual interactive testing inside a disposable desktop guest:
   - Run `G7GFX.EXE status` and `G7GFX.EXE modes` first to confirm edition,
     inbox display driver class, intact recovery files, enumerated VBE modes,
     and honest `AGX_ACCEL_STATE=UNAVAILABLE`.
   - Run `G7GFX.EXE test 1728 1117 32 /dryrun` (or another enumerated high-res
     mode from `modes`), then `G7GFX.EXE test 1728 1117 32 /probe /timeout:15`
     to verify live switching, DWM-safe 5-point surface readback, and automatic
     revert.
   - To verify direct-import compatibility against all three installation WIMs
     on the build host, inspect `build/x64/G7GFX.EXE` with `llvm-readobj`
     against Vista SP2, Windows 7 SP1, and Windows 8.1 `System32`
     DLLs (`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`, `ADVAPI32.dll`).

## Validation

The host exercise covers 11 scenarios including restore failures. A separate
two-CPU QEMU test with the standard VGA device exercised the real Windows
APIs on Vista SP2, 7 SP1 and 8.1 Update x64. See the [hardware record](../../docs/hardware.md)
for the tested modes and separate J516c results. Guest mode switching does
not provide a WDDM display miniport, Direct3D driver or OpenGL ICD.
