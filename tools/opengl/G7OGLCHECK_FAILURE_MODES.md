# Glass7 Live OpenGL ICD E2E Probe (`G7OGLCHECK.EXE`) Failure Modes

This document enumerates all anticipated failure modes for `G7OGLCHECK.EXE`, established **prior to implementation** per `AGENTS.md`.

`G7OGLCHECK.EXE` is a freestanding Windows x64 (`OS=6.00`, `Subsys=6.00`) console probe that exercises the real Windows OpenGL client stack (`opengl32.dll` -> `dxgkrnl.sys` -> `g7ogl.dll`) inside a live Windows guest and verifies hardware/ICD binding, pixel-format selection, triangle rasterization, depth occlusion, and `GL_RGBA`/`GL_BGRA_EXT`/depth `glReadPixels` readback.

---

## 1. Vista 6.0 ABI, Import Safety, and Freestanding Constraints

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGLCHK-ABI-01 | Linking against MSVCRT / UCRT (`msvcrt.dll`, `ucrtbase.dll`, `api-ms-win-crt-*`) or compiler-generated `memset`/`memcpy`/`___chkstk_ms` | Binary fails to launch on minimal Vista/Win7/Win8.1 images or violates zero-CRT policy | Compile `-ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns`, link `-nostdlib` against strictly inbox `kernel32.dll`, `user32.dll`, `gdi32.dll`; supply local `memset`/`memcpy`; place all framebuffer/readback arrays in static `.bss` so every stack frame stays `< 4 KiB`. |
| OGLCHK-ABI-02 | Static import of Win7+/KB-only APIs (e.g., `SetDefaultDllDirectories`, `AddDllDirectory`) or wrong PE OS/Subsystem headers | Binary fails to load on unpatched Windows Vista 6.0 or fails PE header audit | Compile with `-DWINVER=0x0600 -D_WIN32_WINNT=0x0600` and link with `--subsystem,console:6.0 --major-os-version,6 --minor-os-version,0 --major-subsystem-version,6 --minor-subsystem-version,0 --dynamicbase --nxcompat --disable-high-entropy-va --enable-reloc-section --no-insert-timestamp`. Verify via `objdump -p` / `llvm-readobj --coff-imports`. |
| OGLCHK-ABI-03 | DLL search-order hijacking or loader dialog if `opengl32.dll` is statically imported or missing | Unexpected local `opengl32.dll` loaded from working directory, or GUI error popup hanging unattended serial runs | Load `opengl32.dll` dynamically from `%SystemRoot%\System32\opengl32.dll` via `GetSystemDirectoryA` + `LoadLibraryA`, resolve every required `wgl*` and `gl*` entry via `GetProcAddress`, and emit `[G7OGL] result=FAIL` on any missing export. |

## 2. Silent Fallback to Microsoft GDI Generic 1.1 Instead of `g7ogl.dll`

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGLCHK-ICD-01 | Missing/malformed `OpenGLDriverName`, `OpenGLVersion`, or `OpenGLFlags` registry entries under the display adapter class key | `opengl32.dll` silently falls back to Microsoft's software `"GDI Generic"` OpenGL 1.1 renderer; basic GL calls still "succeed", masking broken ICD loading | Query `glGetString(GL_VENDOR)`, `glGetString(GL_RENDERER)`, and `glGetString(GL_VERSION)`; explicitly reject `NULL` strings, reject any renderer containing `"GDI Generic"` or `"Microsoft"`, and strictly require `GL_RENDERER` to start with `"Glass7 "`. |
| OGLCHK-ICD-02 | `g7ogl.dll` fails to load or `DrvValidateVersion` / `DrvDescribePixelFormat` returns 0 | `ChoosePixelFormat` returns a generic software format (`PFD_GENERIC_FORMAT` set without `PFD_GENERIC_ACCELERATED`) | Inspect the selected pixel format with `DescribePixelFormat`; log `pfd_flags`, `color_bits`, `depth_bits`, and `GetModuleHandleA("g7ogl.dll") != NULL`; fail if `PFD_GENERIC_FORMAT` is set or `GL_RENDERER` does not start with `"Glass7 "`. |
| OGLCHK-ICD-03 | `g7ogl.dll` loads on a non-GXP host (e.g., QEMU TCG) vs live Apple Silicon board | Renderer string is `"Glass7 Apple Silicon AGX"` (QEMU/generic) or `"Glass7 Apple M* G*"` (GXP chip-detected) | Require exact prefix `"Glass7 "` rather than hardcoding one SoC string, while logging the full `vendor`, `renderer`, and `version` strings for E2E verification. |

## 3. Win32 Window Creation and Pixel Format Selection

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGLCHK-WIN-01 | Creating a 128x128 overlapped window without `AdjustWindowRect` | Client area shrinks below 128x128 (e.g., ~112x90) due to caption/borders, shifting pixel coordinates and clipping readback | Create a `WS_POPUP | WS_VISIBLE` window (zero non-client frame) at `(32, 32)` with size `128x128` and `WNDCLASSA.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW`; verify `GetClientRect` reports exact `128x128`. |
| OGLCHK-WIN-02 | Omitting `CS_OWNDC` on the OpenGL window class | USER32 may recycle the shared DC between `SetPixelFormat`, `wglCreateContext`, and `SwapBuffers` | Register a dedicated class with `CS_OWNDC`, obtain `HDC` once via `GetDC`, and keep it bound for the lifetime of the probe. |
| OGLCHK-WIN-03 | Hidden or zero-sized window causing empty clip box or skipped ICD framebuffer sizing | `WindowFromDC` / `GetClientRect` / `GetClipBox` returns 0x0 or `DrvSwapBuffers` skips presentation | Show window with `ShowWindow(hwnd, SW_SHOWNOACTIVATE)` and `UpdateWindow(hwnd)` (avoids stealing focus), pump pending messages with a bounded `PeekMessageA` loop, and explicitly set `glViewport(0, 0, 128, 128)`. |
| OGLCHK-PF-01 | `ChoosePixelFormat` fails (`0`), picks <32-bit color or <24-bit depth, or `SetPixelFormat` returns `FALSE` | Rendering lacks depth buffer or fails context creation | Request `PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER`, `PFD_TYPE_RGBA`, `cColorBits = 32`, `cDepthBits = 24`, `cStencilBits = 8`; verify `pf > 0`, `DescribePixelFormat` returns `cColorBits >= 24` and `cDepthBits >= 24`, and `SetPixelFormat` succeeds. |

## 4. OpenGL Context Lifecycle and Rendering Pipeline

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGLCHK-CTX-01 | `wglCreateContext` returns `NULL` or `wglMakeCurrent` returns `FALSE` | Subsequent GL calls become no-ops or return `NULL` strings | Check both return values, log `GetLastError()`, clean up resources, and exit non-zero with `[G7OGL] result=FAIL`. |
| OGLCHK-CTX-02 | Corrupted `GLDISPATCHTABLE` slot or unhandled `glGetError()` state | Silent state failure or access violation | Use standard GL 1.1 state calls (`glViewport`, `glMatrixMode`, `glLoadIdentity`, `glDisable`, `glEnable`, `glDepthFunc`, `glDepthMask`, `glClearColor`, `glClearDepth`, `glClear`, `glBegin`/`glColor3ub`/`glVertex3f`/`glEnd`, `glFinish`, `glReadPixels`, `glGetError`) and assert `glGetError() == GL_NO_ERROR`. |

## 5. `glReadPixels` RGBA/BGRA Readback, Non-Zero Pixel Check, and Depth Occlusion

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGLCHK-RD-01 | All-zero or unrendered framebuffer | Clear or rasterization never executed | Clear to a non-zero asymmetric RGB color `(0x10, 0x20, 0x40, 0xFF)` and assert non-zero pixel count across the 128x128 buffer and exact clear color at background probe point `(8, 8)`. |
| OGLCHK-RD-02 | `GL_RGBA` vs `GL_BGRA_EXT` channel swap bug in `glReadPixels` | Red and Blue channels inverted on readback | Read the full 128x128 buffer twice—once with `GL_RGBA` (`0x1908`) and once with `GL_BGRA_EXT` (`0x80E1`)—and verify every pixel satisfies `bgra.B == rgba.R`, `bgra.G == rgba.G`, `bgra.R == rgba.B`, `bgra.A == rgba.A`. |
| OGLCHK-RD-03 | False-positive depth occlusion test (second triangle never rasterizes at all) | If the back triangle is dropped or clipped, checking only the overlap point falsely passes depth testing | Draw Triangle 1 (front, RED `(255,0,0)` at NDC `z = -0.5` -> window depth `0.25`) then Triangle 2 (back, GREEN `(0,255,0)` at NDC `z = +0.5` -> window depth `0.75`) such that they overlap at `(64, 56)` while leaving clean non-overlapping points `(40, 34)` (front-only RED) and `(36, 98)` (back-only GREEN). Verify all four points: background `(8, 8)` = `(0x10, 0x20, 0x40)`, front-only `(40, 34)` = RED, overlap `(64, 56)` = RED (proving depth occlusion rejected GREEN!), and back-only `(36, 98)` = GREEN (proving Triangle 2 actually rasterized!). |
| OGLCHK-RD-04 | Broken depth buffer write or `GL_DEPTH_COMPONENT` readback | Depth buffer stays constant or uninitialized | Read back `GL_DEPTH_COMPONENT` (`GL_FLOAT`) across the 128x128 buffer and assert `depth(8,8) >= 0.95` (clear `1.0`), `0.20 <= depth(40,34) <= 0.30` (front `0.25`), `0.20 <= depth(64,56) <= 0.30` (occluded overlap kept front `0.25`), and `0.70 <= depth(36,98) <= 0.80` (back `0.75`), with `depth(front) < depth(back) < depth(bg)`. |
| OGLCHK-RD-05 | Calling `glReadPixels` after `SwapBuffers` | OpenGL back-buffer contents may be undefined after swap on non-copy drivers | Call `glFinish()` and all `glReadPixels` checks **before** `SwapBuffers(hdc)`, then call `SwapBuffers(hdc)` and verify it returns non-zero. |

## 6. Teardown and Unattended Execution Safety

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGLCHK-EXIT-01 | Leaking `HGLRC`, `HDC`, `HWND`, or window class on early failure | Resource leak or crash during process exit inside `opengl32.dll` / `g7ogl.dll` `DLL_PROCESS_DETACH` | Centralize cleanup at a single `cleanup:` exit path: `wglMakeCurrent(NULL, NULL)`, `wglDeleteContext`, `ReleaseDC`, `DestroyWindow`, `UnregisterClassA`, `FreeLibrary`. |
| OGLCHK-EXIT-02 | Partial or unparseable output on COM1 / stdout | Automated E2E harness cannot distinguish failure reason | Emit concise single-line `[G7OGL] ...` records via direct `WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), ...)`, always concluding with `[G7OGL] result=PASS` (exit 0) or `[G7OGL] result=FAIL reason=...` (exit non-zero). |
