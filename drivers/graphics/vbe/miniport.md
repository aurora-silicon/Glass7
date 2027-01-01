# Glass7 Bochs VBE XPDM VideoPort Miniport (`G7VBE.SYS`)

Opt-in NT 6.0 / 6.1 (Windows Vista SP2 / Windows 7 SP1) AMD64 XPDM VideoPort
display miniport targeting the emulated `PCI\VEN_1234&DEV_1111` Bochs DISPI VGA
controller exposed by both **QEMU standard VGA (`-vga std`)** and **Glass7
AuroraCsm**.

- Pairs with [G7DISP.DLL](dll/README.md) using standard `IOCTL_VIDEO_*` requests.
  See [Windows 7 qualification](qualification.md) for the full package.
- Strictly freestanding Ring-0 PE32+ driver importing **exclusively** from
  `VIDEOPRT.SYS` (zero `NTOSKRNL.EXE`, `HAL.DLL`, CRT, or FPU/MMX/SSE).
- Windows 8.1 (`NT 6.3`) requires WDDM and does not load XPDM miniports; `G7VBE.SYS`
  is strictly an opt-in NT 6.0 / 6.1 XPDM driver.

## Hardware & Register Contract (AuroraCsm + QEMU `-vga std`)

Verified directly against AuroraCsm's `AuroraCsmDevices.c` / `AuroraCsmMachine.h`
/ `AuroraCsmDsdt.asl` and QEMU's `hw/display/vga.c`:

- **PCI Identity**:
  - `VendorID = 0x1234`, `DeviceID = 0x1111`, `HeaderType & 0x7F = 0x00`
  - `BaseClass = 0x03`, `ProgIf = 0x00`, `SubClass = 0x00` (or `0x80` for
    non-VGA `bochs-display` with BAR2 MMIO)
  - `Command & 0x0002` (PCI Memory Space Enable) required
  - `BAR0` (offset `0x10`): 32-bit or 64-bit prefetchable linear framebuffer
    memory BAR, page-aligned, `>= 0x00100000` (above 1 MiB legacy VGA window),
    `2 MiB <= length <= 256 MiB` (`16 MiB` on the tested AuroraCsm build)
  - Glass7 and QEMU standard VGA expose a 4 KiB MMIO BAR2 at PCI offset
    `0x18`, with DISPI words at `+0x0500`. Older AuroraCsm builds lack
    BAR2 and may fall back to VgaSave when VideoPort omits legacy I/O.
- **Bochs VBE DISPI Registers (`0x01CE` index, `0x01CF` data — 3 bytes `0x01CE..0x01D0`)**:
  - Declared via `HwGetLegacyResources` **only** when `VendorId == 0x1234` and
    `DeviceId == 0x1111` (shareable, I/O space, length 3).
  - Mapped strictly from PnP-assigned `VideoPortGetAccessRanges` results via
    `VideoPortGetDeviceBase` (never hardcoded/arbitrary port I/O; falls back to
    PnP-assigned BAR2 MMIO only if `0x01CE..0x01D0` is absent).
  - Version negotiation: reads `VBE_DISPI_INDEX_ID (0)` first (failing closed on
    non-`0xB0C0..0xB0C5` values before any write), then negotiates `0xB0C5`
    (`ID5`) or `0xB0C4` (`ID4`) to handle QEMU reset state (`0xB0C0` under OVMF)
    as well as AuroraCsm (`0xB0C5`).
  - **Never writes `VBE_DISPI_GETCAPS (0x02)`**: AuroraCsm does not implement
    `GETCAPS` and treats any write to `INDEX_ENABLE` with bit 0 clear as disabling
    VBE (`CsmVgaSetMode(..., FALSE)`).
  - Actual VRAM size is computed as
    `MIN(BAR0_Length, DispiRead(VIDEO_MEMORY_64K) * 65536)` (page-aligned down,
    strictly bounded to `[2 MiB, 256 MiB]`).
- **Mode Switch & Unblank Sequence**:
  1. Verify live `VBE_DISPI_INDEX_ID == DevExt->DispiId` and mode fits inside
     `VramSize`.
  2. Disable VBE (`INDEX_ENABLE = 0`) — mandatory on QEMU before writing
     `XRES`/`YRES`/`BPP`.
  3. Write `XRES`, `YRES`, `BPP = 32`, `BANK = 0`, `VIRT_WIDTH = Width`,
     `VIRT_HEIGHT = Height`, `X_OFFSET = 0`, `Y_OFFSET = 0` (prevents stale
     `VIRT_WIDTH` stride on downscales in AuroraCsm's `CsmVgaSetMode`).
  4. Enable `VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED` (plus
     `VBE_DISPI_NOCLEARMEM` iff `VIDEO_MODE_NO_ZERO_MEMORY` was requested).
  5. Re-write `VIRT_WIDTH = Width`, `X_OFFSET = 0`, `Y_OFFSET = 0` post-enable
     for QEMU parity.
  6. If PnP assigned legacy VGA `0x03C0..0x03DF`, read `0x03DA` and write `0x20`
     (`PAS`) to `0x03C0` so QEMU never stays stuck in `GMODE_BLANK`.
  7. Read back `ID`, `ENABLE`, `XRES`, `YRES`, `BPP`, `VIRT_WIDTH`,
     `VIRT_HEIGHT (>= Height)`, `X_OFFSET`, `Y_OFFSET`. On any mismatch, disable
     VBE and fail closed.

## Supported 32bpp Modes

All candidate modes are 32bpp XRGB8888 (`RedMask=0x00FF0000`,
`GreenMask=0x0000FF00`, `BlueMask=0x000000FF`, `ScreenStride = Width * 4`,
`Frequency = 60`, `VIDEO_MODE_COLOR | VIDEO_MODE_GRAPHICS | VIDEO_MODE_LINEAR`),
8-pixel width aligned, and dynamically filtered to `Stride * Height <= VramSize`:

| Mode | Framebuffer Bytes | Fits in 16 MiB |
| --- | --- | --- |
| `640 x 480` | `1,228,800` | Yes |
| `800 x 600` | `1,920,000` | Yes |
| `1024 x 768` | `3,145,728` | Yes |
| `1152 x 864` | `3,981,312` | Yes |
| `1280 x 720` | `3,686,400` | Yes |
| `1280 x 800` | `4,096,000` | Yes |
| `1280 x 960` | `4,915,200` | Yes |
| `1280 x 1024` | `5,242,880` | Yes |
| `1360 x 768` | `4,177,920` | Yes |
| `1440 x 900` | `5,184,000` | Yes |
| `1600 x 900` | `5,760,000` | Yes |
| `1600 x 1200` | `7,680,000` | Yes |
| `1680 x 1050` | `7,056,000` | Yes |
| `1728 x 1117` | `7,720,704` | Yes |
| `1920 x 1080` | `8,294,400` | Yes |
| `1920 x 1200` | `9,216,000` | Yes |

## IOCTL Contract (`HwVidStartIO`)

- `IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES` — returns `VIDEO_NUM_MODES` (`ModeCount`,
  `sizeof(VIDEO_MODE_INFORMATION)` = 80).
- `IOCTL_VIDEO_QUERY_AVAIL_MODES` — returns array of `VIDEO_MODE_INFORMATION`.
- `IOCTL_VIDEO_QUERY_CURRENT_MODE` — validates live hardware DISPI readback
  against `CurrentModeIndex` (or live boot-handoff table match); detects external
  drift and fails closed with `ERROR_INVALID_FUNCTION` when no valid VBE mode is
  active.
- `IOCTL_VIDEO_SET_CURRENT_MODE` — accepts `ModeIndex` optionally OR'd with
  `VIDEO_MODE_NO_ZERO_MEMORY` (`0x80000000`) and/or `VIDEO_MODE_MAP_MEM_LINEAR`
  (`0x40000000`), rejects unknown flags or out-of-range indices, programs Bochs
  DISPI, and requires full hardware readback verification.
- `IOCTL_VIDEO_RESET_DEVICE` — disables Bochs VBE DISPI (`ENABLE = 0`, clears
  bank/offsets), verifies `(ENABLE & 1) == 0` via readback, and clears `ModeSet`.
- `IOCTL_VIDEO_MAP_VIDEO_MEMORY` — maps verified BAR0 LFB into system space
  preferring `VIDEO_MEMORY_SPACE_MEMORY | VIDEO_MEMORY_SPACE_P6CACHE` with
  uncached fallback, rejects process mappings and invalid lengths, and
  tracks up to 16 concurrent mappings for safe dynamic Win32k mode switches.
- `IOCTL_VIDEO_UNMAP_VIDEO_MEMORY` — validates non-NULL address against the
  active mapping table, rejects untracked or duplicate unmaps with
  `ERROR_INVALID_PARAMETER`, and releases via `VideoPortUnmapMemory`.
- `IOCTL_VIDEO_QUERY_COLOR_CAPABILITIES` — reports direct-color sRGB capabilities.
- `IOCTL_VIDEO_QUERY_POINTER_CAPABILITIES` — reports zero HW pointer flags so
  Windows draws the software cursor.
- `IOCTL_VIDEO_GET_POWER_MANAGEMENT` / `IOCTL_VIDEO_SET_POWER_MANAGEMENT` —
  mirrors PnP `HwGetPowerState` / `HwSetPowerState`. A lost mode triggers
  a `NOCLEARMEM` restore. Mode programming and reset can reselect the
  negotiated DISPI version after a BIOS reset, provided the live ID is in
  the supported family. Resume propagates failure to VideoPort.
- `IOCTL_VIDEO_SET_COLOR_REGISTERS`, `IOCTL_VIDEO_QUERY_PUBLIC_ACCESS_RANGES`,
  `IOCTL_VIDEO_FREE_PUBLIC_ACCESS_RANGES`, `IOCTL_VIDEO_SHARE_VIDEO_MEMORY`,
  `IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY` — fail closed with `ERROR_INVALID_FUNCTION`.

## Failure Mode Register

| ID | Failure Mode | Guard / Mitigation |
| --- | --- | --- |
| `FM-VBE01` | Wrong PCI device claimed | Require `PCIBus`, full 64-byte Type 0 header, `1234:1111`, `Class 03/ProgIf 00/(SubClass 00 or 80)`, `CMD_MEM_ENABLE`, valid BAR0 above 1 MiB. |
| `FM-VBE02` | Arbitrary or unclaimed I/O | Claim `0x01CE..0x01D0` solely via `HwGetLegacyResources` for `1234:1111`; map only PnP-assigned ranges from `VideoPortGetAccessRanges`; zero raw `in`/`out`. |
| `FM-VBE03` | BAR confusion (`0xA0000` or QEMU BAR2 chosen as LFB) | Match exact `RangeStart == bar0Base` from PCI config space with `2 MiB <= length <= 256 MiB` and page alignment. |
| `FM-VBE04` | Unsupported DISPI ID or QEMU `0xB0C0` reset ID | Read `INDEX_ID` before writing; reject outside `0xB0C0..0xB0C5`; negotiate `0xB0C5` or `0xB0C4` and verify readback. |
| `FM-VBE05` | `VBE_DISPI_GETCAPS` clobbering AuroraCsm display | Never write `VBE_DISPI_GETCAPS`; bound modes solely from verified VRAM and alignment. |
| `FM-VBE06` | VRAM overcommitment or integer overflow | `VramSize = MIN(bar0Len, vram64k * 65536)` page-aligned down; 64-bit bounds check on every mode and on `SET_CURRENT_MODE`. |
| `FM-VBE07` | AuroraCsm stale `VIRT_WIDTH` on downscale | Explicitly program `VIRT_WIDTH = Width`, `VIRT_HEIGHT = Height`, `X/Y_OFFSET = 0` before and after enable; verify readback. |
| `FM-VBE08` | QEMU ignoring `XRES`/`YRES`/`BPP` while enabled | Always disable VBE (`ENABLE = 0`) before writing geometry registers. |
| `FM-VBE09` | QEMU `GMODE_BLANK` when `ar_index & 0x20 == 0` | Read `0x03DA` and write `0x20` to `0x03C0` when PnP assigns legacy VGA I/O. |
| `FM-VBE10` | Silent mode failure or external hardware drift | Read back all DISPI geometry/enable regs after `SET_CURRENT_MODE` and on every `QUERY_CURRENT_MODE`; disable VBE and fail closed on mismatch. |
| `FM-VBE11` | `framebuf.dll` high flags in `VIDEO_MODE` | Permit only `VIDEO_MODE_NO_ZERO_MEMORY` and `VIDEO_MODE_MAP_MEM_LINEAR`; reject unknown bits. |
| `FM-VBE12` | Concurrent Win32k mapping overlap / bad unmap | 16-slot active mapping table; reject truncated maps (unmapping immediately) and reject NULL/untracked/duplicate unmaps. |
| `FM-VBE13` | `HwVidResetHw` crash or broken BSOD/reboot display | Non-pageable, lock-free disable guarded by `HwReady` and DISPI ID; always return `FALSE` so HAL/bootvid finishes VGA reset. |
| `FM-VBE14` | Short VRP buffer or size overflow | Validate every `InputBuffer`/`OutputBuffer` pointer and length before access; overflow-check mode array size. |
| `FM-VBE15` | x64 ABI mismatch / invalid PE32+ / Ring-0 SIMD | `_Static_assert` on all WDK x64 struct sizes/offsets & IOCTL codes; freestanding `-nostdlib` / `-mgeneral-regs-only` build against `videoport.def`, `tools/lab/imports.py`, and live Windows 7 SP1 x64 XDDM verification in `firmware/agx/present/verify_xddm.py` and `tools/console/qualify.py`. |
| `FM-VBE16` | Lost VBE mode after power resume | `HwSetPowerState(VideoPowerOn)` verifies hardware readback and restores active mode with `NOCLEARMEM` if hardware reset during sleep/off. |

## Repeatable Build & E2E Verification (macOS)

Requires `x86_64-w64-mingw32-gcc`, `x86_64-w64-mingw32-dlltool`, GNU Make, and
Python 3:

```sh
# Build unified-windows/Glass7/build/x64/G7VBE.SYS
make -C unified-windows/Glass7/drivers/graphics/vbe all
```

Imports are audited against genuine Windows Vista SP2 / Windows 7 SP1 /
Windows 8.1 x64 system DLLs via `tools/lab/imports.py`, and live Windows 7
SP1 x64 multi-resolution (`1280x800`, `1728x1117`, `1920x1080`) XDDM execution
is verified by `firmware/agx/present/verify_xddm.py` and
`tools/console/qualify.py`.

Output:
- `unified-windows/Glass7/build/x64/G7VBE.SYS`
