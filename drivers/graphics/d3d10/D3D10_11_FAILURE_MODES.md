# Glass7 WDDM 1.1 Direct3D 10 / 10.1 / 11 & DXGI UMD (`g7umd10.dll`) Failure Modes

This document enumerates all anticipated failure modes for Glass7's WDDM 1.1 Direct3D 10 / 10.1 / 11 user-mode display driver (`g7umd10.dll`) and DXBC Shader Model 4.0/4.1 decoder (`dxbc_decode.c`), established **prior to implementation** per `AGENTS.md`.

---

## 1. INF Registration & Runtime Discovery Failures

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-REG-01 | `UserModeDriverName` in `g7w11.inf` has only 1 entry (`g7umd.dll`) instead of a 3-entry `REG_MULTI_SZ` | Win7 `dxgi.dll` / `d3d10.dll` / `d3d11.dll` see no D3D10/11 UMD; `D3D11CreateDevice(HARDWARE)` fails with `DXGI_ERROR_UNSUPPORTED` (`0x887A0004`) and falls back to WARP | Document exact 3-entry `REG_MULTI_SZ` order: `g7umd.dll` (D3D9), `g7umd10.dll` (D3D10/10.1), `g7umd10.dll` (D3D11), plus `CopyFiles` staging `g7umd10.dll` into `%11%` (`System32`). |
| D10-REG-02 | Missing or decorated export names in PE export table | `GetProcAddress(hUmd, "OpenAdapter10_2")` returns `NULL`; D3D11 silently rejects hardware driver | Explicit `g7umd10.def` exporting undecorated `OpenAdapter10` and `OpenAdapter10_2`; verified via `llvm-readobj --coff-exports`. |

## 2. WDK Header Version Drift & Win7 SP1 ABI Mismatch

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-ABI-01 | Compiling against WDK 10.0.26100.0 `d3d10umddi.h` without pinning `D3D11DDI_MINOR_HEADER_VERSION=2` | Header defaults to `D3D11DDI_MINOR_HEADER_VERSION=25`, appending Win8/Win10 fields (`DecoderBufferType`, `TextureLayout`, `ppfnRetrieveSubObject`, WDDM 2.0 `DXGIDDICB_PRESENT` fields). Win7 SP1 `d3d11.dll` passes smaller Win7 structs -> OOB reads/writes and instant crash | Pin `-DD3D_UMD_INTERFACE_VERSION=D3D_UMD_INTERFACE_VERSION_WIN7`, `-DD3D10DDI_MINOR_HEADER_VERSION=2`, `-DD3D11DDI_MINOR_HEADER_VERSION=2`, `-DNTDDI_VERSION=0x06010000`, and guard every critical DDI struct size with `_Static_assert`. |
| D10-ABI-02 | Writing `D3D11DDI_DEVICEFUNCS` build-2 recycle slots when runtime passes `BuildVersion < 2` | Overwrites 32 bytes past end of runtime-allocated function table | Check `(pCreateData->Version >> 16) >= 2` before populating `pfnRecycleCommandList`..`pfnRecycleDestroyCommandList`. |
| D10-ABI-03 | Writing `DXGI1_1_DDI_BASE_FUNCTIONS.pfnResolveSharedResource` when runtime passed 7-entry `DXGI_DDI_BASE_FUNCTIONS` | 8-byte buffer overflow in runtime device creation buffer | Gate `pfnResolveSharedResource` strictly on `IS_DXGI1_1_BASE_FUNCTIONS(Interface, Version)`. |
| D10-ABI-04 | Unintended CRT / `__chkstk` / `kernel32` imports under `-O2` | DLL fails to load in restricted Win7 contexts or fails freestanding verification | Link `/nodefaultlib` against only `ntdllp.lib`, define `_fltused = 1` and freestanding `memset`/`memcpy`/`memmove`, keep stack frames `< 4 KiB`, verify import table via `llvm-readobj --coff-imports`. |

## 3. Adapter Negotiation (`OpenAdapter10`, `OpenAdapter10_2`, `GetSupportedVersions`, `GetCaps`)

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-ADP-01 | `OpenAdapter10` writing to `pAdapterFuncs_2` (5 pointers) instead of `pAdapterFuncs` (3 pointers) | 16-byte stack/heap overwrite in `d3d10.dll` | `OpenAdapter10` writes only the 3 fields of `D3D10DDI_ADAPTERFUNCS`; `OpenAdapter10_2` writes all 5 fields of `D3D10_2DDI_ADAPTERFUNCS`. |
| D10-ADP-02 | `GetSupportedVersions` mishandling 2-phase size query (`pSupportedDDIInterfaceVersions == NULL` or insufficient `*puEntries`) | Runtime rejects adapter during enumeration | When buffer is `NULL`, set `*puEntries = count` and return `S_OK`. When `*puEntries < count`, set `*puEntries = count` and return `HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)`. Advertise D3D10.0, D3D10.0_x, D3D10.0_7, D3D10.1, D3D10.1_x, D3D10.1_7, D3D11.0, and D3D11.0_7 versions. |
| D10-ADP-03 | `GetCaps` returning `S_OK` for unknown `D3D10_2DDICAPS_TYPE` without populating `pData` | Win7 SP1 / Win8.1 runtime reads uninitialized garbage caps (e.g., `D3D11_1DDICAPS_*`) | Explicitly handle `D3D11DDICAPS_THREADING`, `D3D11DDICAPS_SHADER`, and `D3D11DDICAPS_3DPIPELINESUPPORT` with `DataSize` validation; return `E_NOTIMPL` for unknown cap types. |
| D10-ADP-04 | Advertising `D3D11DDICAPS_COMMANDLISTS` or `D3D11DDI_3DPIPELINELEVEL_11_0` without complete SM 5.0 / hull / domain / compute execution | Runtime expects unsupported SM 5.0 features or deferred-context command lists | Report `THREADING.Caps = 0` (runtime emulates deferred contexts cleanly), `SHADER.Caps = 0`, and `3DPIPELINESUPPORT` for `10_0 | 10_1` (plus optional safe handling of `11_0` stubs so `D3D11CreateDevice` cleanly negotiates Feature Level `10_1` for `vs_4_0`/`ps_4_0` workloads like `g7d11.exe`). |
| D10-ADP-05 | Calling `CreateDevice` with mismatched `Interface` table pointer | Writing `D3D11DDI_DEVICEFUNCS` into a `D3D10DDI_DEVICEFUNCS` buffer corrupts heap | Dispatch cleanly on `pCreateData->Interface` (`10_0*` -> `pDeviceFuncs`, `10_1*` -> `p10_1DeviceFuncs`, `11_0*` -> `p11DeviceFuncs`). |

## 4. Device Lifecycle, Private Storage, and Error Callback Semantics

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-DEV-01 | Freeing runtime-owned `hDrv*.pDrvPrivate` in `Destroy*` | Heap corruption / crash inside `d3d10.dll` / `d3d11.dll` | Treat `hDrv*.pDrvPrivate` as placement-allocated by the runtime (`CalcPrivate*Size` bytes); only free driver-allocated secondary buffers (e.g., backing pixel memory, shader bytecode copies). |
| D10-DEV-02 | Returning silently from `VOID` DDIs on allocation failure | Runtime assumes object is valid and dereferences empty private state | Always invoke `pUMCallbacks->pfnSetErrorCb(hRTCoreLayer, E_OUTOFMEMORY / E_INVALIDARG)` on any failure inside `VOID` DDIs. |
| D10-DEV-03 | `NULL` function pointers in `DEVICEFUNCS` | Crash when runtime dispatches infrequent DDIs (queries, hazard hints, counter checks, SO, tessellation) | Populate every single slot in `D3D10DDI_DEVICEFUNCS`, `D3D10_1DDI_DEVICEFUNCS`, and `D3D11DDI_DEVICEFUNCS` with a real handler or safe no-op/error-reporting stub. |
| D10-DEV-04 | Failing to create or destroy WDDM 1.1 node-0 kernel context (`pfnCreateContextCb` / `pfnDestroyContextCb`) | `DXGIDDICB_PRESENT` and `pfnRenderCb` fail with invalid context handle, or kernel context leaks on device destruction | Create node-0 context (`NodeOrdinal = 0`, `EngineAffinity = 1`) in `CreateDevice`, store `cmd_buf`/`alloc_list`/`patch_list`, and destroy in `DestroyDevice`. |

## 5. DXGI Base DDI (`PresentDXGI`, `BltDXGI`, `RotateResourceIdentities`, `ResolveSharedResource`)

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-DXGI-01 | Color channel swap (`R8G8B8A8_UNORM` vs `g7w11.sys` KMD `D3DDDIFMT_A8R8G8B8` BGRA) | Red and Blue channels swap on desktop scanout (`g7d11.exe` `visible_frame()` fails) | Explicitly convert `R8G8B8A8_UNORM` <-> BGRA (`A8R8G8B8`) whenever synchronizing a D3D10/11 RGBA surface to/from a KMD `G7_KMD_SURFACE` VidMm allocation or during `BltDXGI` cross-format blits. |
| D10-DXGI-02 | `PresentDXGI` omitting `pDXGIContext` or submitting a resource without a KMD allocation to `pfnPresentCb` | `dxgkrnl` rejects `DXGIDDICB_PRESENT` or `G7Present` returns `STATUS_INVALID_PARAMETER` | Allocate a valid 32-byte `G7_KMD_SURFACE` VidMm allocation via `pfnAllocateCb` for presentable (`D3D10_DDI_BIND_PRESENT`) 2D surfaces; copy CPU shadow pixels into the locked KMD allocation before calling `pfnPresentCb` with exact `pDXGIContext` and `hContext`. |
| D10-DXGI-03 | `CreateResource` with `pPrimaryDesc != NULL` on an incompatible primary format or dimensions exceeding KMD limits (`> 4096` or `> 16 MiB`) | `G7CreateAllocation` fails with `STATUS_INVALID_PARAMETER` | Validate against `G7_KMD_MAX_DIM` / `G7_KMD_MAX_SURFACE_BYTES`; set `pPrimaryDesc->DriverFlags |= DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT` when direct scanout flip is not supported so DXGI cleanly uses blt presentation. |
| D10-DXGI-04 | `RotateResourceIdentities` breaking RTV/SRV pointers or dropping KMD handles | Swapchain backbuffer rotation renders to wrong buffer or crashes on dangling pointer | Swap the internal payload (data pointer, KMD allocation handle, dimensions, format, shadow state) cyclically (`0 <- 1 <- ... <- N-1 <- old 0`) while keeping `G7D10_RESOURCE` struct addresses stable. |
| D10-DXGI-05 | `BltDXGI` ignoring `Rotate`, clipping bounds, or stretch ratio | Out-of-bounds write or distorted swapchain present | Validate and clamp destination rect against target dimensions; handle `IDENTITY`, `ROTATE90`, `ROTATE180`, `ROTATE270` and nearest/bilinear scaling cleanly. |

## 6. Resource Management, Mapping, and Copy Operations

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-RES-01 | Passing non-surface resources (buffers, depth buffers, staging, non-32bpp textures) to `g7w11.sys` `pfnAllocateCb` | `G7CreateAllocation` rejects anything except 32bpp `X8R8G8B8`/`A8R8G8B8` surfaces (`1..4096`, `<= 16 MiB`) | Keep non-presentable/non-shared buffers, textures, depth buffers, and staging resources in UMD heap memory; use `pfnAllocateCb` only for KMD-compatible 32bpp presentable/shared 2D surfaces. |
| D10-RES-02 | Flat `memcpy` of `pInitialDataUP` ignoring `SysMemPitch` or `MipLevels * ArraySize` subresource layout | Corrupt vertex/texture data or OOB read | Copy every subresource (`array * MipLevels + mip`) row-by-row using `min(src_pitch, dst_pitch)` and `row_count`. |
| D10-RES-03 | `ResourceCopyRegion` / `ResourceUpdateSubresourceUP` with `pBox == NULL` vs non-NULL or inverted/OOB box coordinates | Heap corruption or missed copy | Treat `pBox == NULL` as full subresource; reject empty/inverted/OOB boxes cleanly; support buffer byte-range copies and 2D/3D texture sub-box copies. |
| D10-RES-04 | `ResourceMap` returning `RowPitch == 0` or stale pixels on `STAGING` texture after `ResourceCopy(staging, rt)` | `g7d11.exe` `Map(D3D11_MAP_READ)` fails `mapped.RowPitch >= G7_RT_W * 4` or reads black | Always populate `pData`, `RowPitch`, `DepthPitch`; flush any pending GPU/Render3D work before `ResourceCopy` / `ResourceMap(READ)`. |
| D10-RES-05 | `CheckFormatSupport` setting `BLENDABLE` without `RENDERTARGET` or omitting `R8G8B8A8_UNORM` / `B8G8R8A8_UNORM` / `D24_UNORM_S8_UINT` | Runtime rejects RTV/DSV/swapchain creation | Central format descriptor table guaranteeing valid capability flags, exact bytes-per-pixel, and component packing/unpacking for every supported `DXGI_FORMAT`. |

## 7. DXBC Container & SM 4.0/4.1 Bytecode Decoder & Executor (`dxbc_decode`)

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-SHD-01 | Confusing API-level DXBC containers (`'DXBC'` header + chunks) with DDI-level raw `SHDR`/`SHEX` token streams passed to `pfnCreateVertexShader`/`pfnCreatePixelShader` | Decoder fails in either host DXBC tests or live WDDM DDI | Provide both `dxbc_parse_container()` (parses `'DXBC'`, verifies chunk bounds, extracts `RDEF`, `ISGN`, `OSGN`, `SHDR`/`SHEX`) and `dxbc_parse_tokens()` (parses raw `SHDR`/`SHEX` dword streams directly). |
| D10-SHD-02 | Malformed/truncated DXBC header, chunk offset, or string table without NUL terminator | OOB read or crash in UMD | Strict bounds checks on every offset, chunk length, signature table entry, and NUL search (`memchr`-style bounded scan) before reading any byte. |
| D10-SHD-03 | Infinite loop on `inst_len == 0` or desync on `CUSTOMDATA` (`0x35`) blocks | Driver hangs or misparses all subsequent instructions | Reject `inst_len == 0` or `pc + inst_len > num_dwords`; special-case `CUSTOMDATA` using `tokens[pc + 1]` as dword length (`>= 2`). |
| D10-SHD-04 | Unhandled extended opcode/operand tokens (bit 31: `-src`, `abs(src)`, `-abs(src)`, sample offsets) | Misaligned operand decoding and wrong math | Loop over extension tokens (bounded to 4) parsing `D3D10_SB_EXTENDED_OPERAND_MODIFIER` (`NEG`, `ABS`, `ABSNEG`) and `SAMPLE_CONTROLS` before reading register indices/immediates. |
| D10-SHD-05 | Confusing `MASK_MODE`, `SWIZZLE_MODE`, and `SELECT_1_MODE` on 4-component operands, or 2D `cb#[idx]` indexing | Wrong swizzles, broken `dp3`/`dp4`/`mad` with constant buffers, or broken `dcl_temps` | Decode all 3 component selection modes (`SELECT_1` replicates selected lane across all 4 components), support 0D/1D/2D immediate and relative indexing, and handle declaration-specific operand formats (`dcl_temps`, `dcl_constantbuffer`, `dcl_input`, `dcl_input_ps`, `dcl_output`, `dcl_output_siv`, `dcl_resource`, `dcl_sampler`). |
| D10-SHD-06 | `sample` instruction with unbound texture/sampler, NaN UV, or out-of-range register index | Crash or NaN poisoning across framebuffer | Bounds-check all register indices (`v#`, `o#`, `r#`, `cb#[#]`, `t#`, `s#`); return `(0,0,0,0)` for unbound resources/OOB constant reads; handle `WRAP`/`CLAMP`/`MIRROR`/`BORDER` addressing and `POINT`/`LINEAR` filtering cleanly. |
| D10-SHD-07 | Runaway shader loops (`loop`/`endloop`) or division by zero / `rsq(<=0)` | UMD hang or FP trap | Enforce per-invocation instruction step budget (65,536 steps); guard `div`, `sqrt`, `rsq`, `log` against zero/negative/NaN inputs. |
| D10-SHD-08 | `vs_4_0_level_9_1` / `ps_4_0_level_9_1` / `vs_4_0_level_9_3` / `SHEX` (SM 4.1/5.0) chunks ignored | Shaders compiled for FL 9_x or SM 4.1 fail to load | Accept both `SHDR` and `SHEX` fourccs and shader model versions `4.0`, `4.1`, and `5.0` (including `Aon9` feature-level 9 shaders that carry standard SM 4.0 `SHDR` chunks). |

## 8. Input Assembly, Rasterization, Clipping & Output Merger

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| D10-RAS-01 | Missing D3D10/11 `(x + 0.5, y + 0.5)` pixel-center sampling or missing top-left fill tie-breaker | Geometry shifted by 0.5 px; hairline cracks or double-blended seams between adjacent triangles; `g7d11.exe` `nonbg_px` check fails | Evaluate barycentric edge functions at exact `(px + 0.5f, py + 0.5f)` with exact D3D10/11 top-left edge tie-breaker (`dy < 0 || (dy == 0 && dx > 0)` in Y-down CW orientation). |
| D10-RAS-02 | Inverted CW/CCW backface culling sign in Y-down screen space | Front-facing quads culled and back-facing magenta triangle drawn (`g7d11.exe` `ok_cull` fails) | In Y-down screen space, `area2 = (x1 - x0)*(y2 - y0) - (y1 - y0)*(x2 - x0)`: `area2 > 0` is CW (front when `FrontCounterClockwise == FALSE`), `area2 < 0` is CCW (back). Explicitly verify against `g7d11.exe`'s 24 vertices. |
| D10-RAS-03 | Division by `w <= 0` when vertices lie behind camera (`z_clip < 0`) | Infinite/NaN screen coordinates or entire screen overwritten | Homogeneous near-plane clipping (`z >= 0` and `w > 1e-6f`) before perspective divide; reject degenerate/non-finite triangles. |
| D10-RAS-04 | Incorrect `DrawIndexed` index format (`R16_UINT` vs `R32_UINT`), `BaseVertexLocation` sign/overflow, or strip cut values (`0xFFFF` / `0xFFFFFFFF`) | Crash on negative vertex index or garbage triangles across strip restarts | Validate `BaseVertexLocation` in signed 64-bit arithmetic, check vertex buffer byte bounds, and honor D3D10 strip-cut indices. |
| D10-RAS-05 | Missing `ClearRenderTargetView` / `ClearDepthStencilView` format handling or ignoring `DepthEnable`/`BlendEnable`/`RenderTargetWriteMask`/`ScissorRect` | Wrong background color, broken depth occlusion, or ignored alpha blend | Implement full RTV/DSV clear, depth compare/write, alpha/color blend factors + ops, write masks, and scissor clipping. |
