# Glass7 Windows 7 SP1 x64 Direct3D / Aero E2E Probe (`G7D3D.EXE`)

G7D3D checks four parts of the Windows 7 SP1 x64 graphics stack.

1. It queries the kernel adapter with D3DKMT, enumerates DXGI adapters
   and reads the current display registry values.
2. It checks the active theme, non-client drawing, DWM composition and
   timing. The [live glass check](../aero/) verifies transparency separately.
3. It reports D3D9 DLL origin, device creation, vertex processing, fixed
   function geometry and a shader model 2.0 draw. Five fixed-function and
   two shader pixels are checked before presentation.
4. It separately creates a 9Ex device, queries its LUID and state, draws
   a triangle, checks two pixels and calls PresentEx.

See [failure cases](FAILURE_MODES.md). Use a trusted application directory
and working directory. The probe permits app-local code by design.

## Build Dependencies & Commands

Required on build host:
- GNU Make
- `x86_64-w64-mingw32-gcc` (GCC MinGW-w64 x86_64)
- `x86_64-w64-mingw32-windres` (resource compiler for `RT_MANIFEST` + `VS_VERSION_INFO`)

Runtime dependencies on Windows 7 SP1 x64:
- **Zero UCRT / CRT / D3DX / D3DCompiler dependencies.**
- Static imports strictly from inbox Windows 7 x64 libraries: `KERNEL32.dll`,
  `USER32.dll`, `GDI32.dll`, `ADVAPI32.dll`.
- Dynamically loaded at runtime: `ntdll.dll`, `gdi32.dll` (`D3DKMT*`),
  `%SystemRoot%\System32\dxgi.dll`, `dwmapi.dll`, `uxtheme.dll`, and
  unrestricted `d3d9.dll`.

```sh
# Build build/x64/G7D3D.EXE from Glass7 root:
make -C tools/d3dprobe

# Clean only d3dprobe build outputs:
make -C tools/d3dprobe clean
```

## Usage on a Disposable Windows 7 SP1 x64 Guest

Never changes settings or system files; requires no elevation (`asInvoker`).

```bat
REM Default run with stdout redirected to file (works on XDDM, app-local WineD3D, and WDDM):
G7D3D.EXE > probe.txt

REM Also mirror output to a file via flag (path is never echoed into the log):
G7D3D.EXE /out:C:\Glass7\probe.txt

REM Hold presented probe window visible for 1500 ms (bounded 0..5000 ms):
G7D3D.EXE /hold:1500 > probe.txt

REM Strict candidate gates (flags accept --flag or /flag, case-insensitive):
G7D3D.EXE --require-wddm --require-aero --require-shader --require-system-d3d9 > probe.txt
G7D3D.EXE --require-hw-vp > probe.txt
```

To test an app-local D3D9 implementation (e.g. WineD3D), place the candidate
`d3d9.dll` (and its companion DLLs) in the same directory as `G7D3D.EXE` and
run `G7D3D.EXE`. The probe calls `LoadLibraryW(L"d3d9.dll")` without path
restriction and reports `d3d9_system=0` and `d3d9_applocal=1`.

### Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | Probe window succeeded, `d3d9_hal_ok=1`, and all requested `--require-*` gates passed. |
| `1` | Probe completed cleanly (`probe_complete=1`) with all HRESULTs logged, but D3D9 HAL or a requested `--require-*` gate failed (expected on current XDDM). |
| `2` | Invalid/out-of-range CLI arguments or stdout/`/out` write failure. |
| `3` | Unsupported OS or architecture (requires NT 6.0–6.3 AMD64). |
| `4` | Fatal probe window creation/sizing failure. |

## Signal Format (`key=value` Schema)

Every line emitted on stdout is strictly ASCII `key=value` terminated with CRLF
(`\r\n`), matching `^[a-z0-9_]+=(0x[0-9A-F]{8}|-?[0-9]+)$`. Unattempted
`*_hr` / `*_nt` fields report `0xFFFFFFFF` (never `0x00000000`). No file paths,
usernames, hostnames, driver/GPU strings, LUIDs, serials, or raw desktop pixels
are ever logged.

### Key Groups

- **OS & display**: `os_major`, `os_minor`, `os_build`, `os_sp_major`, `os_arch`,
  `safe_mode`, `rdp_session`, `disp_w`, `disp_h`, `disp_bpp`, `disp_hz`,
  `disp_monitors`, `disp_primary_ok`, `disp_vga_compat`, `reg_key_ok`,
  `reg_has_umd`, `reg_has_xddm_drv`, `reg_accel_level` (`-1` if absent).
- **WDDM / D3DKMT / DXGI**: `d3dkmt_api_ok`, `d3dkmt_open_nt`, `d3dkmt_open_ok`,
  `d3dkmt_drvver_nt`, `wddm_ver` (`1000`=1.0, `1105`=1.1, `1200`=1.2),
  `d3dkmt_seg_nt`, `wddm_vram_mb`, `wddm_sysmem_mb`, `wddm_shared_mb`,
  `d3dkmt_umd_dx9`, `dxgi_dll_ok`, `dxgi_factory_hr`, `dxgi_adapters`,
  `dxgi_vendor`, `dxgi_device`, `dxgi_vram_mb`, `dxgi_shared_mb`,
  `wddm_detected`.
- **Window, Themes & DWM/Aero**: `wnd_ok`, `wnd_w`, `wnd_h`, `wnd_client_w`,
  `wnd_client_h`, `uxtheme_dll`, `theme_active`, `theme_app`, `theme_name_hr`,
  `theme_is_aero`, `theme_draw_ok`, `theme_draw_changed`, `theme_draw_shades`,
  `win_nc_draw_ok`, `win_nc_changed`, `win_nc_shades`, `dwm_dll`,
  `dwm_enabled_hr`, `dwm_enabled`, `dwm_nc_hr`, `dwm_nc_enabled`, `dwm_ext_hr`,
  `dwm_ext_w`, `dwm_ext_h`, `dwm_capbtn_hr`, `dwm_capbtn_w`, `dwm_capbtn_h`,
  `dwm_color_hr`, `dwm_color_argb`, `dwm_opaque`, `dwm_timing_hr`,
  `dwm_timing_ok`, `dwm_refresh_hz`, `dwm_compose_hz`, `dwm_refresh_cnt`,
  `dwm_refresh_delta`, `dwm_pixels_drawn`, `dwm_composed`, `aero_basic_ok`,
  `aero_glass_ok`.
- **Direct3D 9**: `d3d9_dll`, `d3d9_dll_err`, `d3d9_system`, `d3d9_applocal`,
  `d3d9_has_create`, `d3d9_has_ex`, `d3d9_obj_ok`, `d3d9_adapters`,
  `d3d9_mode_hr`, `d3d9_mode_w`, `d3d9_mode_h`, `d3d9_mode_fmt`,
  `d3d9_ident_hr`, `d3d9_vendor`, `d3d9_device`, `d3d9_subsys`, `d3d9_rev`,
  `d3d9_drv_ver_hi`, `d3d9_drv_ver_lo`, `d3d9_ms_basic_render`, `d3d9_sw_ident`,
  `d3d9_check_hal_hr`, `d3d9_caps_hr`, `d3d9_devcaps`, `d3d9_caps_hwrast`,
  `d3d9_caps_hwtnl`, `d3d9_caps_pure`, `d3d9_vs_major`, `d3d9_vs_minor`,
  `d3d9_ps_major`, `d3d9_ps_minor`, `d3d9_max_tex_w`, `d3d9_max_tex_h`,
  `d3d9_rt_cnt`, `d3d9_ref_caps_hr`, `d3d9_dev_hw_hr`, `d3d9_dev_sw_hr`,
  `d3d9_hal_dev_ok`, `d3d9_vp_mode` (`0`=none, `1`=SW fallback, `2`=HW),
  `d3d9_ff_draw_hr`, `d3d9_ff_readback_hr`, `d3d9_ff_bb_fmt`,
  `d3d9_ff_px_match` (`0..5`), `d3d9_ff_px_ok`, `d3d9_ff_present_hr`,
  `d3d9_ff_ok`, `d3d9_shader_supported`, `d3d9_vdecl_hr`, `d3d9_vs_hr`,
  `d3d9_ps_hr`, `d3d9_shader_draw_hr`, `d3d9_shader_readback_hr`,
  `d3d9_shader_px_match` (`0..2`), `d3d9_shader_px_ok`,
  `d3d9_shader_present_hr`, `d3d9_shader_ok`, `d3d9_hal_ok`.
  The [SM2 trial](../../firmware/agx/SHADER_TRIAL.md) also reports
  `d3d9_shader_fence` and `d3d9_shader_mask` from the loaded Glass7
  driver, then checks both arms of a separate conditional VS with
  `d3d9_shader_branches`. The driver identity heuristic still classifies
  g7umd as a software renderer. Use the two VP mode fields for device
  creation and match the fence and mask with the host for GPU execution.
- **Direct3D 9Ex**: `d3d9ex_obj_hr`, `d3d9ex_obj_ok`, `d3d9ex_adapters`,
  `d3d9ex_luid_hr`, `d3d9ex_luid_ok`, `d3d9ex_luid_match_kmt`, `d3d9ex_mode_hr`,
  `d3d9ex_dev_hw_hr`, `d3d9ex_dev_sw_hr`, `d3d9ex_dev_ok`, `d3d9ex_vp_mode`,
  `d3d9ex_state_hr`, `d3d9ex_draw_hr`, `d3d9ex_readback_hr`,
  `d3d9ex_px_match` (`0..2`), `d3d9ex_px_ok`, `d3d9ex_present_hr`, `d3d9ex_ok`.
- **Honest Summary**:
  - `d3d9_hw_capable`: `1` iff HAL HW VP succeeded with `HWRASTERIZATION` +
    `HWTRANSFORMANDLIGHT` and no software-renderer identifier.
  - `d3d9_sw_fallback`: `1` iff HAL device succeeded via SW VP fallback, lacks
    `HWRASTERIZATION`, or matches a known software renderer (e.g. WARP/SwiftShader).
  - `probe_tier`:
    - `0` = probe window failed
    - `1` = GDI/window only, no D3D9 HAL (typical current XDDM)
    - `2` = D3D9 HAL OK, without kernel WDDM or using non-system `d3d9.dll` (e.g. app-local WineD3D on XDDM)
    - `3` = kernel WDDM + system D3D9 HAL + D3D9Ex OK, without DWM Aero Glass or SM 2.0 shaders
    - `4` = kernel WDDM + system D3D9 HAL + SM 2.0 shaders + D3D9Ex + DWM Aero Glass all OK
  - `probe_ms`: elapsed wall time in milliseconds.
  - `probe_pass`: `1` if all active gates passed, else `0`.
  - `probe_complete`: always `1` on the final line of a complete run.

Use `--require-linear` for a separate D3D9 texture check after the shader
draw. The probe draws a textured quad and reads back four texel centers,
two edge midpoints and the four-way average. It requires
`d3d9_linear_px_match=7` and `d3d9_linear_hr=0x00000000`. The PS20
disposable media includes this check. Pass `--require-linear` to the
WDDM receipt tool to enforce it when replaying a capture. It tests
magnification on the software sampler and does not qualify GPU texturing.

Use `--require-depth` for a separate D3D9 depth and stencil check after the
shader/linear passes. It checks `D3DFMT_D24S8` and `D3DFMT_D16` with
`CheckDeviceFormat` and `CheckDepthStencilMatch`, binds each depth surface,
and verifies nine readback points across four quadrants before `Present`:
near-before-far Z rejection on `D24S8`, `D3DRS_ZWRITEENABLE=FALSE` write
masking, depth-only clear preserving stencil, `D3DRS_COLORWRITEENABLE=0`
depth blocking with `D3DRS_STENCILZFAIL=D3DSTENCILOP_KEEP`, two-sided
stencil (`CW` `INCRSAT` vs `CCW` `ZERO`), asymmetric `D3DCMP_LESS` stencil
testing (`(ref & mask) < (buf & mask)`), and near-before-far Z rejection on
`D16`. Emits `d3d9_depth_zcmp_caps`, `d3d9_depth_stencil_caps`,
`d3d9_depth_d24s8_hr`, `d3d9_depth_d16_hr`, `d3d9_depth_hr`,
`d3d9_depth_px_match` (`0..9`), and `d3d9_depth_ok` (`0`/`1`), requiring
`d3d9_depth_ok=1` (`d3d9_depth_px_match=9`, all HRESULTs `0x00000000`) to
pass.
