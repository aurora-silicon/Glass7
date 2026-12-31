# Glass7 AMD64 XDDM GDI Display Driver (`G7DISP.DLL`)

Freestanding NT 6.0 / NT 6.1 (Windows Vista SP2 / Windows 7 SP1 x64) kernel-mode
session display DLL built for the VideoPort miniport `G7VBE.SYS` over standard
`IOCTL_VIDEO_*` requests for 32-bpp linear `XRGB8888` framebuffers.

See [FAILURE_MODES.md](FAILURE_MODES.md) for the pre-implementation failure
register (`FM-D01`–`FM-D18`).

## Architecture

- **Loader & PE32+ Contract**: Native kernel-mode DLL (`IMAGE_SUBSYSTEM_NATIVE`
  6.0, `IMAGE_FILE_DLL`, valid `CheckSum`, `DYNAMIC_BASE | NX_COMPAT`, `.pdata`
  `UNWIND_INFO` v1, `DIR64` `.reloc`, zero FPU/MMX/SSE/AVX or `__chkstk`).
  Exports `DrvEnableDriver` at `AddressOfEntryPoint` and imports strictly 12
  NT4–NT6.1 functions from `WIN32K.SYS`.
- **VideoPort Contract**: Uses only standard `IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES`,
  `IOCTL_VIDEO_QUERY_AVAIL_MODES`, `IOCTL_VIDEO_QUERY_CURRENT_MODE`,
  `IOCTL_VIDEO_SET_CURRENT_MODE`, `IOCTL_VIDEO_RESET_DEVICE`,
  `IOCTL_VIDEO_MAP_VIDEO_MEMORY`, and `IOCTL_VIDEO_UNMAP_VIDEO_MEMORY`.
  Filters strictly to 32-bpp linear `XRGB8888` (`0x00FF0000` / `0x0000FF00` /
  `0x000000FF`) modes.
- **Surface & GDI Rendering**: Creates a top-down GDI-managed `BMF_32BPP`
  standard bitmap surface via `EngCreateBitmap(..., BMF_TOPDOWN | BMF_NOZEROINIT,
  pjScreen)` and `EngAssociateSurface(..., HOOK_BITBLT | HOOK_COPYBITS)`.
  All unhooked GDI operations render natively through `win32k.sys`.
- **Software Cursor**: Declares zero hardware cursor capabilities and explicitly
  delegates `DrvSetPointerShape` via `SPS_DECLINE` (with safe `DrvMovePointer`
  no-op) so Windows Vista/7's sprite manager renders monochrome, color, and
  32-bpp alpha cursors with automatic sprite exclusion.
- **Safe Fast Paths with Engine Fallback**:
  - `DrvBitBlt`: Accelerates unmasked 32-bpp `PATCOPY` (solid brush),
    `BLACKNESS`, `WHITENESS`, `NOOP`, and trivial-xlate 32-bpp `SRCCOPY`
    with `DC_TRIVIAL`/`DC_RECT`/`DC_COMPLEX` clipping, signed stride support,
    and `VIDEO_MODE_NO_64_BIT_ACCESS` compliance; falls back untouched to
    `EngBitBlt` for all other inputs.
  - `DrvCopyBits`: Accelerates 32-bpp trivial-xlate copies and overlapping
    4-quadrant self-scrolls (matching `CLIPOBJ_cEnumStart` direction to scroll
    quadrant); falls back untouched to `EngCopyBits` for all other inputs.
  - Both hooks delegate user-memory bitmaps to GDI. Direct access requires
    a kernel address range covering every row, including negative strides.
    When GDI supplies bitmap bounds the entire span must fit inside them.
- **Honest Capabilities**: Zero fake AGX, DirectDraw, WDDM, or OpenGL ICD caps.

## Build & Verification

```sh
# Build ../../../../build/x64/G7DISP.DLL
make -C drivers/graphics/vbe/dll all

# Static PE32+ / WIN32K.SYS import / MinGW ABI / determinism audit
make -C drivers/graphics/vbe/dll verify

# Full verification: PE audit + ASan/UBSan host E2E behavioral suite
make -C drivers/graphics/vbe/dll e2e
```
