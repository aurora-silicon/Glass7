# Failure Modes for Windows 8.1 Update x64 (Build 9600) WDDM 1.1 & Hardware DWM Composition

Comprehensive audit and empirical verification of Glass7's shared WDDM 1.1
display stack (`g7w11.sys`, `g7umd.dll`, `g7w11.inf`, `d3dcheck.c`, `package.py`,
`run.cmd`, and `Makefile`) on **Windows 8.1 Update x64 (NT 6.3 Build 9600)**.

Per [AGENTS.md](../../../AGENTS.md), Glass7 maintains **one shared implementation**
across Windows Vista SP2 (Build 6002), Windows 7 SP1 (Build 7601), NT 6.2
compatibility mode (Build 9200), and Windows 8.1 Update (Build 9600). Every fix
in [win81-wddm-compat.patch](win81-wddm-compat.patch) preserves 100% backward
compatibility with Vista SP2 and Windows 7 SP1 (both `PS20=1` and `PS20=0`).

---

## FM-01: INF `[Manufacturer]` Exclusion Blocks PnP Matching on NT 6.2 / 6.3 (`g7w11.inf`)

* **Hazard**: Original `g7w11.inf` declared
  `%Provider%=Models,NTamd64.6.1,NTamd64.6.2` with an empty `[Models.NTamd64.6.2]`
  section and no `NTamd64.6.3` section.
* **How it fails on Windows 8.1**: SetupAPI picks the highest decorated
  `[Models.NTamd64.<major>.<minor>]` section with version `<=` the running OS
  version. On Build 9600 (`6.3`), SetupAPI selects `[Models.NTamd64.6.2]`, finds
  zero hardware IDs, and refuses to match `PCI\VEN_1234&DEV_1111`. `pnputil -i -a`
  leaves the PCI VGA device permanently bound to inbox `display.inf`
  (`Microsoft Basic Display Adapter`, `BasicDisplay.sys`).
* **Fix**: Declare `NTamd64.6.0,NTamd64.6.1,NTamd64.6.2,NTamd64.6.3` under
  `[Manufacturer]` and map `%Adapter%=Glass7,PCI\VEN_1234&DEV_1111` in all four
  sections.

## FM-02: INF `FeatureScore` Ranking vs Windows 8.1 Inbox `display.inf` (`MSBDA`) & `VgaCompatible`

* **Hazard**: Windows 8.1 replaces Win7's `vga.inf` with `display.inf`
  (`Microsoft Basic Display Adapter`, `MSBDA`), which matches compatible ID
  `PCI\CC_0300`, sets `FeatureScore = FB`, and sets
  `AddProperty = GenericDriverInstalled,,,,1`.
* **Ranking rules**: Lower `FeatureScore` has higher priority (`D0`/`D1` WDDM 1.3,
  `E0`/`E1` WDDM 1.2, `F6` WDDM 1.1, `F8` WDDM 1.0, `FB` MSBDA, `FC`/`FF` XDDM).
  Claiming `D1`/`E0` on a WDDM 1.1 (`0x2005`) driver is dishonest; leaving
  `FeatureScore` unset defaults to `FF` and loses to `MSBDA` (`FB`). Setting
  `VgaCompatible = 1` breaks WDDM start.
* **Fix**: Keep honest `FeatureScore=F6` (`0xF6 < 0xFB`), `VgaCompatible=0`,
  `InstalledDisplayDrivers=g7umd`, and `UserModeDriverName=g7umd.dll` (single D3D9
  UMD entry so Windows 8.1 `d3d11.dll`/`d3d10_1.dll` load inbox `d3d10level9.dll`
  over `g7umd.dll`).

## FM-03: Security Catalog `OS`/`OSAttr`, Dual Signing, and `TRUST_E_BASIC_CONSTRAINTS` (`package.py`)

* **Hazard 1 (`OSAttr`)**: Original `package.py` hardcoded `OS_ATTR = "2:6.1"` and
  catalog OS `"7X64"`, targeting Windows 7 only.
* **Hazard 2 (Empirical `0x80096019` on `CA:TRUE` leaf certs)**: Windows 8.1
  `SetupAPI` (`DRIVERSTORE IMPORT VALIDATE` / `WinVerifyTrust`) **rejects**
  Authenticode leaf certificates carrying `basicConstraints=critical,CA:TRUE`
  with `0x80096019` (`TRUST_E_BASIC_CONSTRAINTS`), popping an interactive red
  Windows Security warning that stalls unattended `pnputil -i -a`. Keeping
  `basicConstraints=critical,CA:FALSE` with `keyUsage=critical,digitalSignature`
  and `extendedKeyUsage=codeSigning` passes Build 9600 validation silently with
  `0x00000000` (`Signer Score = 0x0F000000`).
* **Fix**: Use `mkcat_nt6.NT6_X64_OS_STR` (`VistaX64,7X64,8X64,6_3X64`) and
  `mkcat_nt6.NT6_X64_OSATTR` (`2:6.0,2:6.1,2:6.2,2:6.3`), keep `CA:FALSE` on the
  ephemeral leaf cert, and dual-sign PE binaries with SHA-1 (`-h sha1 -ph`) +
  nested SHA-256 (`-h sha256 -ph -nest`) while keeping SHA-1 catalog signatures
  compatible with unpatched Vista/Win7 SP1 as well as Win8.1.

## FM-04: `DXGK_DRIVERCAPS` Buffer Tail Size (`0x210` bytes) & PE Subsystem (`miniport.c`, `Makefile`)

* **Hazard 1**: Windows 8.1 `dxgkrnl.sys` queries `DXGKQAITYPE_DRIVERCAPS` with
  `OutputDataSize = 0x210` bytes (larger than WDDM 1.1 `sizeof(DXGK_DRIVERCAPS)`).
  Zeroing only `sizeof(*caps)` leaves trailing WDDM 1.2/1.3 cap fields
  (`SupportNonVGA`, `PreemptionCaps`, `SupportDirectFlip`) uninitialized if the
  caller did not pre-zero the buffer.
* **Hazard 2**: Linking with `/subsystem:native,6.01` and `/subsystem:windows,6.01`
  prevents loading the shared binary on Vista SP2 (NT 6.0).
* **Fix**: Zero the full `q->OutputDataSize` in `G7QueryAdapterInfo` (`miniport.c`)
  and link with `/subsystem:native,6.00` / `/subsystem:windows,6.00` (`Makefile`).
  WDDM 1.2/1.3 optional DDIs (`DxgkDdiStopDeviceAndReleasePostDisplayOwnership`,
  `DxgkDdiSystemDisplayEnable/Write`) are NOT required when registering
  `DXGKDDI_INTERFACE_VERSION_WIN7` (`0x2005`) and `DXGKDDI_WDDMv1` (`0x1000`).

## FM-05: BugCheck `0x119` (`VIDEO_SCHEDULER_INTERNAL_ERROR`) on No-PCI-IRQ Adapters (`miniport.c`, `present.inc`)

* **Empirical Failure Mode**: On stock QEMU `-vga std` (`PCI_INTERRUPT_PIN = 0`),
  Windows 8.1 `dxgkrnl.sys` still starts WDDM 1.1 drivers even with zero
  `CmResourceTypeInterrupt` descriptors (`pci_irq = 0`) — unlike Win7/custom
  Aurora QEMU. However, without a kernel `KINTERRUPT` registered for the adapter,
  `DxgkCbSynchronizeExecution(DeviceHandle, notify, &f, 0, &done)` returns
  `STATUS_SUCCESS` with `done = FALSE`. Original `finish()` returned
  `STATUS_UNSUCCESSFUL` (`0xC0000001`) from `G7SubmitCommand`, triggering an
  immediate **BugCheck `0x119 (0x2, STATUS_UNSUCCESSFUL)`** in `dxgmms1.sys` on
  the very first paging/present submission!
* **Fix**: Track `a->has_pci_irq` while parsing `TranslatedResourceList` in
  `G7StartDevice`, initialize `a->finish_lock` (`KSPIN_LOCK`), and in `finish()`
  use `DxgkCbSynchronizeExecution` when `a->has_pci_irq` is set (preserving exact
  Win7/Aurora behavior) and fall back to `KeAcquireSpinLock(&a->finish_lock)` +
  `notify(&f)` at `DISPATCH_LEVEL` when `!a->has_pci_irq`.

## FM-06: Windows 8.1 `d3d10level9.dll` Mandates Three 16-Bit FL 9_1 Formats (`umd_kmd.h`, `umd_caps.inc`, `umd_resource.inc`, `umd_raster.inc`)

* **Empirical Failure Mode**: Disassembly of Windows 8.1 `d3d10level9.dll`
  (`0x1800148a0` FL 9_1 validation table) revealed that Build 9600 mandates three
  16-bit formats that Windows 7 SP1 `d3d10level9.dll` did NOT require:
  1. `DXGI_FORMAT_B5G6R5_UNORM` -> `D3DDDIFMT_R5G6B5` (requires RT, offscreen RT,
     offscreen plain, texture, cubemap, volume texture)
  2. `DXGI_FORMAT_B5G5R5A1_UNORM` -> `D3DDDIFMT_A1R5G5B5` (offscreen plain,
     texture, cubemap, volume texture)
  3. `DXGI_FORMAT_B4G4R4A4_UNORM` -> `D3DDDIFMT_A4R4G4B4` (offscreen plain,
     texture, cubemap, volume texture)
  Without them, `D3D11CreateDevice(FL_9_1)` and `D3D10CreateDevice1(FL_9_1)` both
  failed with `E_NOINTERFACE` (`0x80004002`), causing `dwm.exe` to fail with
  `0x8898008d` (`MILERR_NO_HARDWARE_DEVICE`) and silently fall back to WARP!
* **Fix**: Implement full software support under `G7_LAB_PS20` for all three 16-bit
  formats: format tables, 2 BPP pitch/sizing, 16-bit texel decoding (`R5G6B5`,
  `A1R5G5B5`, `A4R4G4B4`) with exact channel replication, `R5G6B5` `Clear`,
  `ColorFill`, and 32-bit shadow-buffer rasterization + pack-back in
  `umd_draw_common`.

## FM-07: `d3d9.dll` `FORMATOP_MEMBEROFGROUP_ARGB` Bitmask Rejects `A4R4G4B4` (`umd_caps.inc`)

* **Empirical Failure Mode**: Windows 8.1 `d3d9.dll` (`0x18001c72c` / `0x18005d8be`)
  validates every `FORMATOP` advertising `FORMATOP_MEMBEROFGROUP_ARGB` (`0x80000`)
  against the 64-bit bitmask `0x1B83F00000` (indexed by `D3DDDIFORMAT` enum value).
  Bit 26 (`D3DDDIFMT_A4R4G4B4 = 26`) is **0** (forbidden). Setting
  `FORMATOP_MEMBEROFGROUP_ARGB` on `A4R4G4B4` causes `d3d9.dll` to silently reject
  the entire D3D9 HAL (`Direct3DCreate9` fails `GetDeviceCaps` with
  `D3DERR_NOTAVAILABLE` `0x8876086A` and `Direct3DCreate9Ex` reports a zero LUID).
* **Fix**: Omit `FORMATOP_MEMBEROFGROUP_ARGB` / `FORMATOP_CONVERT_TO_ARGB` from
  `D3DDDIFMT_R5G6B5`, `D3DDDIFMT_A1R5G5B5`, and `D3DDDIFMT_A4R4G4B4` in
  `g7_umd_formats[]`. Both `d3d10level9.dll` FL 9_1 and `d3d9.dll` / `d3d9ex` HAL
  pass 100%.

## FM-08: Windows 8.1 `dwmcore.dll` & `d2d1.dll` Emit `vs_2_0` `MOVA` + Relative Constant Addressing (`umd_sm2.h`, `umd_sm2.inc`, `umd_lower.inc`)

* **Empirical Failure Mode**: Live DDI tracing on Windows 8.1 caught 382
  `G7UmdCreateVertexShaderFunc` failures (`D3DERR_NOTAVAILABLE`, `0x8876086A`)
  inside `dwm.exe` on `0x84`-byte `dwmcore.dll` shaders and `0x390`-byte `d2d1.dll`
  shaders. Decoding the exact failing tokens proved 100% of them failed on:
  * `D3DSIO_MOVA` (`0x2E`): writing integer rounded lanes into `a0` (`D3DSPR_ADDR`,
    including multi-component masks like `mova a0.xy, r2.yzww` in `d2d1.dll`!)
  * Relative constant addressing `cN[a0.<comp>]` (`D3DSHADER_ADDRMODE_RELATIVE = 0x2000`
    followed by an extra `a0.x`/`a0.y`/`a0.z`/`a0.w` relative address token in
    `vs_2_0`, increasing `inst_len` by 1 per relative operand).
* **Fix**: Implement full `G7_SM2_OP_MOVA` (IEEE-754 round-to-nearest-even into
  4-lane `INT a0[4]`), `G7_SM2_REG_ADDR`, `G7_SM2_SRC.rel_addr`, variable-length
  `vs_2_0` relative-token decoding (and `vs_1_1` implicit `a0.x`), safe bounds
  checking (returning `0.0f` for out-of-range `cN[a0]` per D3D9 spec), and
  `G7_SM2_FLAG_HAS_RELADDR` guard in `umd_lower_stage`. Failed VS count dropped
  from `382` to **`0`**.

## FM-09: Windows 8.1 `dxgkrnl!DXGDEVICE::Lock` Forbids `pfnLockCb` on Non-Owner Opened Shared Resources (`umd_resource.inc`)

* **Empirical Failure Mode**: Live DDI tracing on Windows 8.1 caught `dwm.exe`
  tearing down and recreating its swapchain 66+ times because
  `G7UmdDrawIndexedPrimitive` returned `E_INVALIDARG` (`0x80070057`) whenever
  `dwm.exe` sampled a cross-process opened shared texture (`res->opened_shared = 1`).
  Disassembly of Build 9600 `dxgkrnl.sys` (`DXGDEVICE::Lock`, `0x74d02..0x750de`)
  proved that Windows 8/8.1 added an explicit security gate: when a hardware WDDM
  adapter (`(DXGADAPTER+0x11c & 0x08) == 0`, i.e., `!m_bSoftwareDevice`) calls
  `D3DKMTLock` / `pfnLockCb` on a non-primary allocation belonging to a shared
  resource (`DXGRESOURCE+0x04 & 0x01`) that this device did NOT create
  (`(DXGRESOURCE+0x04 & 0x02) == 0`), `dxgkrnl` **unconditionally rejects the
  lock with `STATUS_INVALID_PARAMETER` (`0xC000000D` -> `E_INVALIDARG`)**
  regardless of `D3DDDICB_LOCKFLAGS`!
* **Fix**: In `umd_map_subres` (`umd_resource.inc`, under `G7_LAB_PS20`), when
  `pfnLockCb` returns `E_INVALIDARG` on an `opened_shared` 32-bit surface, bounce
  through a device-owned temporary KM allocation (`umd_alloc_temp_km_surf`) using
  `G7_RENDER_OP_BLT` (`umd_submit_km_blt_1to1` -> `pfnRenderCb` with
  `WriteOperation = 0` on the shared source, which `dxgkrnl` permits for GPU
  texture sampling!), lock the device-owned shadow allocation, and on
  `umd_unmap_subres` copy back if writable and free the shadow allocation. Zero
  overhead on Windows 7 SP1 where direct `pfnLockCb` succeeds on the first try.

## FM-10: Silent DWM Fallback to `Microsoft Basic Render Driver` (WARP) & Always-On DWM

* **Hazard**: Unlike Windows 7 SP1, Windows 8.1 `dwm.exe` is **always on** and
  cannot be disabled via `DwmEnableComposition`. If `g7w11.sys` fails to start or
  `g7umd.dll` fails `d3d10level9.dll` FL 9_1 admission, `dwm.exe` silently runs on
  `Microsoft Basic Render Driver` (`VID=0x1414, DID=0x008C`, `d3d10warp.dll`),
  while `DwmIsCompositionEnabled` still returns `TRUE`!
* **Verification invariants enforced by `verify_win81_wddm.py`**:
  1. `G7W11` service `4 RUNNING`, zero BSOD, zero Code 39/43/52.
  2. `D3DKMT`: `open_ok=1`, `wddm_ver=1105`, `pci_bdf=0x00000200`, `vram_mb=16`,
     `umd9=g7umd.dll`, `atype=0x0000000B` (`RenderSupported=1`,
     `DisplaySupported=1`, `SoftwareDevice=0`).
  3. `DXGI`: primary adapter (index `0`) is `vid=0x1234 did=0x1111 vram_mb=16`
     (`luid_match=1`, explicitly NOT `0x1414:0x008C`).
  4. `D3D10CreateDevice1` FL 9_1 (`fl91_hr=0x00000000 level=0x00009100`) AND
     `D3D11CreateDevice` FL 9_1 + Win8.1 DWM `0x21` (`fl91_hr=0x00000000
     level=0x00009100 dwm_hr=0x00000000 dwm_level=0x00009100`) succeed on Glass7.
  5. Live `dwm.exe` module audit (`run.cmd`) confirms `G7W11 dwm_umd=1 dwm_warp=0`
     (`g7umd.dll` loaded inside `dwm.exe`, `d3d10warp.dll` NOT loaded!).
  6. Live DWM timing ticks (`tim_hr=0x00000000 hz=60 comp_hz=60 dref>0 comp_ok=1`),
     `dwm_post en=1 stable=1`, and QMP screenshot confirms crisp rendered Win8.1
     desktop!
  7. Note: Windows 8/8.1 removed translucent Aero Glass blur (`opq=1`), so
     `G7GLASS` `verified=0` / `D3DCHECK glass_live=0` is expected OS behavior.

## FM-11: OS Version Lies (`6.2.9200` vs `6.3.9600`), Removed `UxSms`, & D3D11 Probe (`d3dcheck.c`, `run.cmd`, `package.py`)

* **`GetVersionEx` lie**: Without a Win8.1 manifest GUID, Build 9600 reports
  `6.2.9200`. Glass7 probes use `ntdll!RtlGetVersion` (reporting honest `6.3.9600`)
  and handle `dwMajorVersion == 6 && dwMinorVersion >= 2` uniformly to preserve
  NT 6.2 compatibility.
* **`run.cmd` OS gate**: Updated `ver | findstr` to accept `6.0.6002`, `6.1.7601`,
  `6.2.9200`, and `6.3.9600`.
* **Removed `UxSms`**: Guarded `net stop/start uxsms` in `package.py --aero` with
  `sc.exe query uxsms >nul 2>&1`.
* **D3D11 FL 9_1 probe**: Added dynamic System32 `d3d11.dll` `D3D11CreateDevice`
  probe in `d3dcheck.c` (using `DriverType = D3D_DRIVER_TYPE_UNKNOWN` (`0`) with
  explicit `IDXGIAdapter*`, avoiding `E_INVALIDARG` from `D3D_DRIVER_TYPE_HARDWARE`
  + non-NULL adapter, and never allowing WARP fallback).

## FM-12: Windows 8.1 Charms Hot-Corner Z-Band Occlusion (`EdgeUiInputTopWndClass` vs `G7GFX.EXE`)

* **Empirical Failure Mode**: Windows 8.1 places invisible `6x6` Charms/Start
  hot-corner windows (`EdgeUiInputTopWndClass`) in the immersive Z-order band
  `ZBID_IMMERSIVE_EDGY` above all desktop `HWND_TOPMOST` (`ZBID_DESKTOP`) windows
  at all four screen corners. `G7GFX.EXE surface /hold:2200` validates
  `WindowFromPoint(pt) == hwnd` at `(1, 1)`, `(w-2, 1)`, `(1, h-2)`, `(w-2, h-2)`
  before drawing; on Windows 8.1 those 1-pixel-from-edge coordinates hit
  `EdgeUiInputTopWndClass`, returning `READBACK_EXIT=40` (`G7GFX_EX_PROBE_WND_FAIL`).
* **Fix**: In `run.cmd`, keep `/hold:2200` unchanged on Vista SP2 (`6.0.6002`) and
  Win7 SP1 (`6.1.7601`), and use `/hold:0` on NT 6.2/6.3 (`6.2.9200`/`6.3.9600`),
  which still exercises full `800x600` surface creation, fill, 5-point `SetPixel` +
  `GdiFlush` + `GetPixel` readback (`READBACK_POINTS_PASSED=5`, `READBACK_EXIT=0`,
  `RESULT=PASS`) without mutating `g7gfx.c`.
