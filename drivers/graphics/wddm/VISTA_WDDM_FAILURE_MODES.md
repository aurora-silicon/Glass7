# Windows Vista SP2 x64 (Build 6002) WDDM & Aero Glass Failure Modes

Failure-mode audit and empirical resolution record for adapting Glass7's shared
WDDM display driver (`g7w11.sys`, `g7umd.dll`, `g7w11.inf`, `Makefile`,
`package.py`, `run.cmd`) so **one binary and package** works across Windows
Vista SP2 x64 (NT 6.0, Build 6002, WDDM 1.0), Windows 7 SP1 x64 (NT 6.1,
Build 7601, WDDM 1.1), and Windows 8.1 Update x64 (NT 6.3, Build 9600).

All struct sizes, version constants, and OS checks below were verified directly
against WDK `10.0.26100.0` headers (`dispmprt.h`, `d3dkmddi.h`, `d3dukmdt.h`,
`d3dumddi.h`, `dwmapi.h`, `d3dkmthk.h`), disassembly of Windows Vista SP2 x64
(`dxgkrnl.sys`, `d3d9.dll`, `dwmapi.dll`, `milcore.dll`, `ntdll.dll`,
`ntoskrnl.exe`, `hal.dll`) and Windows 7 SP1 x64 (`d3d9.dll`), and live 2-boot
Windows Vista SP2 x64 QEMU verification.

---

## 1. PE Header & Loader Version Gates (`Makefile`)

| Hazard | Original State | Vista SP2 Failure Mode | Fix in `vista-wddm-compat.patch` |
| --- | --- | --- | --- |
| `g7w11.sys` PE OS/Subsystem version | `/subsystem:native,6.01 /version:6.01` | Vista `MmLoadSystemImage` / SCM rejects `6.01 > 6.00` (Code 39 / `STATUS_INVALID_IMAGE_WIN_64` or service load failure). | Link with `/subsystem:native,6.00 /version:6.00`. |
| `g7umd.dll` PE OS/Subsystem version | `/subsystem:windows,6.01 /version:6.01` | Vista loader (`LdrLoadDll`) refuses DLLs requiring OS/subsystem `6.01` (`ERROR_OLD_WIN_VERSION` / `STATUS_REVISION_MISMATCH`), preventing `d3d9.dll` from loading `g7umd.dll`. | Link with `/subsystem:windows,6.00 /version:6.00`. |
| Compile-time `NTDDI_VERSION` / `_WIN32_WINNT` | `0x06010000` / `0x0601` | Allows accidental use of Win7-only kernel/ntdll exports without compile-time warning. | Compile with `-DNTDDI_VERSION=0x06000200 -D_WIN32_WINNT=0x0600 -DWINVER=0x0600` while keeping `-DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WIN7` and `-DD3D_UMD_INTERFACE_VERSION=D3D_UMD_INTERFACE_VERSION_WIN7` so dual-mode runtime gating has access to both Vista and Win7 field definitions. |
| Kernel / UMD static imports | `ntoskrnl.exe`, `hal.dll`, `ntdll.dll` (incl. `TpAllocWork`/`TpPostWork`/`TpWaitForWork`/`TpReleaseWork`, `NtQuerySystemInformation`, `RtlGetVersion`) | Any Win7-only import causes instant load failure on Vista SP2. | Verified against Vista SP2 `ntoskrnl.exe` (1,886 exports), `hal.dll` (81 exports), and `ntdll.dll` (1,809 exports): **0 missing imports** for both `PS20=1` (27 KMD + 9 UMD) and `PS20=0` (16 KMD + 4 UMD). |

---

## 2. KMD (`g7w11.sys`) WDDM 1.0 vs WDDM 1.1 ABI Hazards

Measured `sizeof()` deltas on x64 between `DXGKDDI_INTERFACE_VERSION_VISTA`
(`0x1052`) / `DXGKDDI_INTERFACE_VERSION_VISTA_SP1` (`0x1053`) and
`DXGKDDI_INTERFACE_VERSION_WIN7` (`0x2005`):

| Structure | Vista x64 | Win7 x64 | Hazard & Runtime Gating |
| --- | --- | --- | --- |
| `DRIVER_INITIALIZATION_DATA` | **496 B** | **568 B** | Hardcoding `init.Version = DXGKDDI_INTERFACE_VERSION_WIN7` (`0x2005`) and setting `DxgkDdiRenderKm` / `DxgkDdiQueryVidPnHWCapability` fails on Vista SP2 `dxgkrnl.sys` (expects `0x1052`/`0x1053` and copies 496 B). **Fix**: call `RtlGetVersion` in `DriverEntry`; on NT `6.0` set `init.Version = (sp >= 1) ? DXGKDDI_INTERFACE_VERSION_VISTA_SP1 : DXGKDDI_INTERFACE_VERSION_VISTA` and leave Win7-only DDIs NULL; on NT `>= 6.1` keep `DXGKDDI_INTERFACE_VERSION_WIN7` (`0x2005`) and both Win7 DDIs. Asserted via `_Static_assert(FIELD_OFFSET(DRIVER_INITIALIZATION_DATA, DxgkDdiDescribePageTable) == 496)`. |
| `DXGK_DRIVERCAPS` | **336 B** | **528 B** | **CRITICAL (Code 43 / kernel buffer overflow)**: Vista SP2 `dxgkrnl.sys` passes `OutputDataSize == 336` (`0x150`). Checking `OutputDataSize < 528` returns `STATUS_BUFFER_TOO_SMALL`, and writing `WDDMVersion` at +336 overflows 192 B of kernel memory. **Fix**: require `OutputDataSize >= FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion)` (asserted `== 336`), compute `win7_caps = (a->k.Version >= DXGKDDI_INTERFACE_VERSION_WIN7 && q->OutputDataSize >= sizeof(*caps))`, zero only the bounded size, and write Win7-only `WDDMVersion` and GDI `PresentationCaps` only when `win7_caps` is TRUE. |
| `DXGKRNL_INTERFACE` | 184 B (`0xB8`) | 184 B (`0xB8`) | Same size on Vista/Win7, larger on Win8.1. **Fix**: zero `a->k` and copy `min(k->Size, sizeof(a->k))` in `G7StartDevice`. |
| `DXGK_CONTEXTINFO`, `DXGKARG_SUBMITCOMMAND` | 20 B / 80 B | 24 B / 88 B | Win7 appends tail fields (`Reserved`, `DmaBufferVirtualAddress`) that `g7w11.sys` never reads, writes, or bulk-zeroes. Safe on Vista and Win7. |
| `G7CreateAllocation` (`memory.inc`) | 1..128 allocs | 1..128 allocs | In `#else` (`PS20=0`), `G7CreateAllocation` previously rejected `q->NumAllocations != 1`. Multi-buffer swapchains require looping over `1..128` allocations with pool rollback on failure, matching the `#ifdef G7_LAB_TRIANGLE` path. |
| PCI interrupt resource (`PCI_INTERRUPT_PIN`) | Required | Required | Vista SP2 `dxgkrnl.sys` requires a PCI interrupt resource (`CmResourceTypeInterrupt`) in `TranslatedResourceList` to start WDDM. Stock QEMU `-vga std` sets `PCI_INTERRUPT_PIN = 0`, leaving `G7W11` `STATE : 1 STOPPED` with `vga.dll` fallback; patched QEMU (`<PATCHED_QEMU>` with `PCI_INTERRUPT_PIN = 1`) starts `G7W11` cleanly (`STATE : 4 RUNNING`). |

---

## 3. UMD (`g7umd.dll`) WDDM 1.0 vs WDDM 1.1 ABI Hazards

Verified directly against Vista SP2 `d3d9.dll` and Win7 SP1 `d3d9.dll`:

- **Vista SP2 `d3d9.dll`** (`0x7ff7b41ed73`–`0x7ff7b41ed8c`): calls `OpenAdapter` with `Interface = 9`, `Version = 0x000C` (`D3D_UMD_INTERFACE_VERSION_VISTA`). In `CreateDevice` (`0x7ff7b41f103`), passes `pDeviceFuncs` pointing to a **792-byte (`0x318`)** table at `adapter + 0x278`, **immediately followed** by `pAdapterFuncs` at `adapter + 0x590` (`0x278 + 0x318 == 0x590`).
- **Win7 SP1 `d3d9.dll`** (`0x7ff7aa08ff6`–`0x7ff7aa0900f`): calls `OpenAdapter` with `Interface = 9`, `Version = 0x2003` (`D3D_UMD_INTERFACE_VERSION_WIN7`), checks returned `DriverVersion >= 0x2000`, and allocates a **968-byte (`0x3C8`)** `D3DDDI_DEVICEFUNCS`.

| Hazard | Vista x64 | Win7 x64 | Failure Mode & Fix |
| --- | --- | --- | --- |
| `D3DDDI_DEVICEFUNCS` buffer overflow in `G7UmdCreateDevice` | **792 B (`0x318`)** | **968 B (`0x3C8`)** | **CRITICAL**: Unconditionally zeroing 968 B and writing 22 Win7-only DDIs overflows 176 B over `pAdapterFuncs` and adapter state in Vista `d3d9.dll`. **Fix**: define `G7_VISTA_DEVICEFUNCS_SIZE = offsetof(D3DDDI_DEVICEFUNCS, pfnCreateVideoProcessor)` (asserted `== 792u`); gate zero size and Win7 DDI population on `ad->runtime_ver >= D3D_UMD_INTERFACE_VERSION_WIN7`. |
| `OpenAdapter` `DriverVersion` mismatch | `0x000C` | `0x2003` | Return `(pOpenData->Version >= D3D_UMD_INTERFACE_VERSION_WIN7) ? D3D_UMD_INTERFACE_VERSION_WIN7 : D3D_UMD_INTERFACE_VERSION_VISTA`. |
| `D3DDDI_DEVICECALLBACKS` | 176 B (`0xB0`) | 176 B (`0xB0`) | Exact match (22 callbacks on both Vista and Win7). |
| `D3DDDIARG_CREATEDEVICE`, `D3DDDICB_*` | Smaller prefix | Larger tail | `g7umd.dll` never accesses Win7-only tail fields (`CommandBuffer`, `_ADVSCH_`). Safe on Vista and Win7. |

---

## 4. INF, Catalog, and Driver Signing Hazards (`g7w11.inf`, `package.py`, `run.cmd`)

| Hazard | Original State | Vista SP2 Failure Mode | Fix |
| --- | --- | --- | --- |
| INF `[Manufacturer]` OS decoration | `Models,NTamd64.6.1,NTamd64.6.2` | Vista SP2 is NT `6.0`; SetupAPI / `pnputil` finds zero matching hardware models. | Use `%Provider%=Models,NTamd64.6.0` and `[Models.NTamd64.6.0]`, targeting Vista SP2 (6.0), Win7 SP1 (6.1), and Win8.1 (6.3) x64 from one section. |
| Catalog `OS` and `OSAttr` (`package.py`) | `"7X64"` / `"2:6.1"` | Vista SP2 SetupAPI rejects catalogs whose `OSAttr` excludes `2:6.0`. | Use `cat.NT6_X64_OS_STR` (`"VistaX64,7X64,8X64,6_3X64"`) and `cat.NT6_X64_OSATTR` (`"2:6.0,2:6.1,2:6.2,2:6.3"`). |
| SHA-1 test-signing | Ephemeral SHA-1 cert + SHA-1 PE (`-ph`) + Catalog v1 | Unpatched Vista SP2 rejects SHA-256 signatures with Code 52 / error 577. | Preserved SHA-1 cert, PE, and Catalog v1 signing unchanged. |
| `run.cmd` OS build gate | `findstr /l /c:"6.1.7601"` | Exits immediately with RC 64 on Vista SP2 (`6.0.6002`). | Accept `6.0.6002`, `6.1.7601`, and `6.3.9600`. |

---

## 5. Empirical Runtime Failure Modes Resolved in Live Vista SP2 x64 Boots

Live QEMU testing on Windows Vista SP2 x64 exposed four concrete runtime
failure modes beyond the static ABI deltas above; all four were diagnosed from
debugcon traces and Vista system DLL disassembly and fixed cleanly:

### 5.1 Missing VidPn Recommendation DDIs (`modes.inc`, `dispatch.inc`)
- **Symptom**: After `G7StartDevice` succeeded on Vista SP2, `dxgkrnl.sys` queried `DxgkDdiRecommendVidPnTopology` and `DxgkDdiRecommendFunctionalVidPn`. Both returned `STATUS_NOT_SUPPORTED`, leaving no active VidPn path and forcing fallback to `vga.dll`.
- **Fix**: Implemented `add_identity_path`, `G7RecommendVidPnTopology` (adding identity source `0` -> target `0` primary path), and `G7RecommendFunctionalVidPn` (pinning `800x600x32` `A8R8G8B8` source mode and preferred target mode). Fully standard WDDM 1.0/1.1 behavior, preserving Win7 compatibility.

### 5.2 Vista Transparent Glass Video Memory Threshold — Event 9021 (`miniport.c`)
- **Symptom**: `g7w11.sys` + `g7umd.dll` loaded and passed D3D9/9Ex checks, but Vista `dwmapi.dll` (ordinal 118) / `uxsms` logged Desktop Window Manager Event `9021` (insufficient video memory for transparent glass) because `dwmapi.dll` requires `0.5 * VideoMemorySize >= 5 * W * H * 4` (19.2 MiB at 800x600x32) and WinSAT computes `VideoMemorySize = DedicatedVideoMemory + DedicatedSystemMemory`. With only BAR0 (16 MiB) and an aperture segment, `0.5 * 16 MiB = 8 MiB < 19.2 MiB`.
- **Fix**: In `G7QueryAdapterInfo(DXGKQAITYPE_QUERYSEGMENT)`, when `a->k.Version < DXGKDDI_INTERFACE_VERSION_WIN7` (WDDM 1.0 only), expose a 3rd 64 MiB `PopulatedFromSystemMemory` segment (`DedicatedSystemMemory = 64 MiB`), raising WinSAT's `VideoMemorySize` to `16 + 64 = 80 MiB` (`0.5 * 80 = 40 MiB >= 19.2 MiB`). On Win7+ (`Version >= DXGKDDI_INTERFACE_VERSION_WIN7`), the 2-segment layout is completely unchanged.

### 5.3 Multi-Buffer Swapchain Allocation Batching (`umd_resource.inc`, `memory.inc`)
- **Symptom**: Vista DWM (`milcore.dll`) creates multi-surface primary/backbuffer swapchain resources (`SurfCount > 1`). `G7UmdCreateResource` previously rejected `Primary` with `SurfCount != 1` and issued individual `pfnAllocateCb` calls per subresource instead of registering all buffers under a single `hKMResource`.
- **Fix**: Allow `Primary` with `SurfCount <= 16` and non-texture `RenderTarget` swapchains (`is_swapchain_km`) to defer and batch all subresources into a single `pfnAllocateCb` call under one `hKMResource`, and update `memory.inc`'s `#else` (`PS20=0`) path to accept `1..128` allocations with clean rollback.

### 5.4 `Dwm.exe` `0xc0000005` Crash at `d3d9.dll+0x202f4` — Missing `DDCAPS_BLT` (`umd_caps.inc`)
- **Symptom**: `winsat dwm` passed (`winsat_rc=0`), `Dwm.exe` started and opened `g7umd.dll`, then crashed immediately on startup with Application Error Event ID `1000`:
  ```text
  Faulting application Dwm.exe, version 6.0.6002.18005
  Faulting module d3d9.dll, version 6.0.6002.18005, exception code 0xc0000005, fault offset 0x00000000000202f4
  ```
- **Disassembly Root Cause** (Vista SP2 x64 `d3d9.dll`, `ImageBase = 0x7ff7b400000`):
  1. `0x7ff7b420298` (`D3D9SetDisplayModeLH`): calls UMD `pfnFlush` (`G7UmdFlush`) at `0x7ff7b4202d6`, then executes `0x7ff7b4202f4: bt dword ptr [rbx + 0x48], 0xf` (testing `D3DDDI_RESOURCEFLAGS.Primary`, bit 15) where `rbx` (`r8`, 3rd arg = primary `D3D9_LH_SURFACE*`) is **`NULL`**.
  2. Caller `0x7ff7b438790` (Vista DWM fullscreen swapchain mode-set after taking VidPn ownership via `D3D9SetVidPnSourceOwner`) fetches `[swapchain + 0x48]->m_hKernelHandle` (`[surface + 0x20]`), which was `NULL`.
  3. During adapter enumeration (`CD3DEnum::EnumAdapter`, `0x7ff7b40dbe5..0x7ff7b40dc08` in Vista; `0x7ff7aa35d0e..0x7ff7aa35d28` in Win7), `d3d9.dll` checks `D3DCAPS9.Caps` returned by `D3DDDICAPS_GETD3D9CAPS`:
     - `bt dword ptr [rdi + 0x8], 0x19` (`DDCAPS_NOHARDWARE = 0x02000000`)
     - `test byte ptr [rdi + 0x8], 0x40` (`DDCAPS_BLT = 0x00000040`)
     Because `g7_umd_fill_d3d9_caps()` set `c->Caps = D3DCAPS_READ_SCANLINE` (`0x00020000`) without `DDCAPS_BLT` (`0x00000040`), `d3d9.dll` set `adapterInfo->bNoDDrawSupport = 1` (`[rbx + 0x2ec] = 1`).
  4. With `bNoDDrawSupport == 1`, both `CSwapChain::Init` (`0x7ff7b431d3f..0x7ff7b431d50`) and `CDriverSurface::CDriverSurface` (`0x7ff7b44345f..0x7ff7b44346c`) **skipped primary surface creation**, leaving `m_hKernelHandle == NULL` while still creating the backbuffer (`RenderTarget | NotLockable`), causing `D3D9SetDisplayModeLH` to dereference `NULL` immediately after `G7UmdFlush`.
  5. Win7 DWM avoided this path because Win7 uses `dwmcore.dll` + `d3d10level9.dll`/DXGI, whereas Vista DWM uses `milcore.dll` + D3D9Ex fullscreen swapchain.
- **Fix**: Define `#define G7_DDCAPS_BLT 0x00000040u` in `umd_caps.inc` and include it in `c->Caps` (`G7_DDCAPS_BLT | D3DCAPS_READ_SCANLINE` for `PS20=1`, `G7_DDCAPS_BLT` for `PS20=0`; `G7UmdBlt` genuinely implements fill/copy/stretch blts).
- **Win7 Transparency**: Verified in both Vista and Win7 `d3d9.dll` (`0x7ff7b411676..0x7ff7b41167e`) that `IDirect3D9::GetDeviceCaps` masks `D3DCAPS9.Caps` with `0x02020000` before returning to applications, so user apps continue to see only `D3DCAPS_READ_SCANLINE` while fullscreen D3D9/9Ex primary creation works properly on both Vista SP2 and Win7 SP1.

---

## 6. Verified Live Vista SP2 x64 E2E Results

Verified via `drivers/graphics/wddm/verify_vista_wddm.py` (which checks
`git apply --check drivers/graphics/wddm/vista-wddm-compat.patch`, applies the
patch to a scratch tree, builds both `PS20=1` and `PS20=0`, checks PE `6.00`
headers and `0` missing Vista SP2 imports, packages a signed `--ps20 --aero`
ISO, and runs a 2-boot disposable Vista SP2 x64 QEMU verification emitting
`<OUT_DIR>/vista_wddm_e2e.json`):

- **Install Boot (Boot 1)**: `G7W11 install=0` (`pnputil -i -a D:\g7w11.inf` clean install with SHA-1 test cert & multi-NT6 catalog).
- **Cold Boot (Boot 2, `snapshot=on`)**:
  - Service & KMT: `G7W11` `STATE : 4 RUNNING`, `open_ok=1`, `umd_mask=1`, `umd9=g7umd.dll`, `pci=0x00000200`, `vram_mb=16`.
  - WinSAT: `G7W11 winsat_rc=0`.
  - `G7GFX.EXE surface`: `LIVE_W=800`, `LIVE_H=600`, `LIVE_BPP=32`, `READBACK_POINTS_PASSED=5/5`, `RESULT=PASS`.
  - `D3DCHECK.EXE --request-composition`:
    - `env os=6.0.6002 sp=2 arch=64`
    - `dwm dll=1 en=1 nc=1 ext=144x164 cap=95x27`
    - `dwm_col argb=0x45409EFE opq=0 tim_hr=0x00000000 hz=60 comp_hz=60 comp_ok=1`
    - `glass run=1 ext_hr=0x00000000 occ=0 dr=156 db=157 dr2=156 db2=157 ok=1`
    - `d3d9` HWVP (`vs=2.0`, `ps=2.0`, `match=4/4`, `ok=1`) & `d3d9ex` HWVP (`luid_match=1`, `match=4/4`, `ok=1`)
    - `dwm_post en=1 stable=1`
    - `summary wddm=1 d3d9=1 d3d9ex=1 dwm=1 glass_cfg=1 glass_live=1`
  - `G7D3D.EXE`: `wddm_detected=1`, `d3dkmt_umd_dx9=1`, `d3d9_hal_ok=1`, `d3d9_ff_ok=1`, `d3d9_shader_ok=1`, `d3d9_shader_translated=2`, `d3d9_linear_px_match=7`, `d3d9_linear_aniso_match=3`, `d3d9_depth_px_match=9`, `d3d9_depth_ok=1`, `d3d9ex_ok=1`, `dwm_composed=1`, `aero_glass_ok=1`, `probe_complete=1`.
  - `G7GLASS.EXE`: `G7GLASS composition=1 themed=1 opaque=0 red_delta>0 blue_delta>0 verified=1` (`red_delta=176..188`, `blue_delta=176..196`).
  - **DWM Stability**: `dwm.exe` running (`uxsms` `STATE : 4 RUNNING`), **0** Application Error Event ID `1000` crashes, **0** post-WinSAT DWM errors.
