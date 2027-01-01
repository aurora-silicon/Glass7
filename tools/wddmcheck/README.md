# Glass7 Windows 7 x64 WDDM 1.1 Diagnostic (`G7WDDM.EXE`)

Small freestanding PE32+ AMD64 console diagnostic for distinguishing WDDM 1.1
(`1105`) from WDDM 1.1 prerelease (`1102`), WDDM 1.0 (`1000`), and XDDM on the
physical active display.

- Zero CRT/UCRT; static imports strictly `KERNEL32.dll`, `USER32.dll`, `GDI32.dll`.
- Dynamic `ntdll.dll` (`RtlGetVersion`) and `gdi32.dll` (`D3DKMT*`) only.
- Requires no arguments, no window, no D3D9, no DXGI, and no DWM/Aero.
- Strictly read-only; emits ~410 bytes (hard-capped `< 500` ASCII bytes) of
  numeric `key=value` CRLF lines suitable for direct `COM1` redirection.

## Build

```sh
make -C tools/wddmcheck
make -C tools/wddmcheck clean
```

Output: `../../build/x64/G7WDDM.EXE`.

## Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | Physical active non-RDP non-safe-mode display opened via D3DKMT and `KMTQAITYPE_DRIVERVERSION >= 1105` (WDDM 1.1 release or newer). |
| `1` | Completed cleanly (`wddm_done=1`), but active display is XDDM, WDDM 1.0 (`1000`), WDDM 1.1 prerelease (`1102`), RDP/safe mode, or driver version query failed. |
| `2` | Stdout write or output-budget error. |
| `3` | Unsupported OS (`< NT 6.0`) or non-AMD64. |

## Key Schema

- OS/session: `os_maj`, `os_min`, `os_bld`, `rdp`, `safe`.
- Physical active display: `disp_ok`, `disp_flg` (`DISPLAY_DEVICEW.StateFlags`),
  `disp_w`, `disp_h`, `disp_bpp`.
- Adapter open: `kmt_api`, `open_via` (`0`=fail, `1`=`D3DKMTOpenAdapterFromGdiDisplayName`,
  `2`=`D3DKMTOpenAdapterFromHdc` single-display HDC), `open_nt`, `open_ok`, `vidpn`.
- WDDM version (`KMTQAITYPE_DRIVERVERSION = 13`): `ver_nt`, `wddm_ver`
  (`1000`=1.0, `1102`=1.1 prerelease, `1105`=1.1, `1200`=1.2, `1300`=1.3),
  `wddm_10`, `wddm_11_pre`, `wddm_11`.
- Kernel caps & adapter info:
  - `c12_nt`, `c12_val`, `gdi_kmcb` (`KMTQAITYPE_WDDM_1_2_CAPS = 17`; bit 3
    `0x08` = `SupportKernelModeCommandBuffer` for Win7 GDI HW accel; reports
    `c12_nt=0xC000000D` and `gdi_kmcb=-1` on vanilla Win7 SP1 `dxgkrnl.sys`
    where type 17 is not implemented).
  - `va_nt`, `va_sup` (`KMTQAITYPE_VIRTUALADDRESSINFO = 12`).
  - `umd_mask` (`KMTQAITYPE_UMDRIVERNAME = 1`; bit 0=DX9, bit 1=DX10, bit 2=DX11).
  - `pci_bdf` (`KMTQAITYPE_ADAPTERADDRESS = 6`; `0x00BBDDFF` or `0xFFFFFFFF`).
  - `vram_mb` (`KMTQAITYPE_GETSEGMENTSIZE = 3`), `flip_hw`
    (`KMTQAITYPE_FLIPQUEUEINFO = 5`), `atype` (`KMTQAITYPE_ADAPTERTYPE = 15`).
- Completion: `wddm_done=1`.
