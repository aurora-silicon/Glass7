# Glass7 Windows OpenGL Installable Client Driver (`g7ogl.dll`) Failure Modes

This document enumerates all anticipated failure modes for Glass7's Windows x64 OpenGL Installable Client Driver (`g7ogl.dll`), established **prior to implementation** per `AGENTS.md`.

---

## 1. Windows Registry Registration & ICD Discovery

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-REG-01 | Missing `OpenGLDriverName` or `OpenGLVersion` / `OpenGLFlags` under the display adapter software key in `g7w11.inf` | `opengl32.dll` never loads `g7ogl.dll` and silently falls back to Microsoft GDI Generic 1.1 | Document exact `AddReg` entries for `g7w11.inf`: `HKR,,OpenGLDriverName,0x00010000,g7ogl.dll`, `HKR,,OpenGLVersion,0x00010001,0x00000001`, `HKR,,OpenGLFlags,0x00010001,0x00000003`, and `CopyFiles` into `%11%` (`System32`). |
| OGL-REG-02 | Missing or mangled ICD `Drv*` exports | `opengl32.dll` rejects the ICD during `LoadLibrary` / `GetProcAddress` probing | Explicit `g7ogl.def` exporting all required `Drv*` entry points cleanly; verified via `llvm-readobj --coff-exports`. |
| OGL-REG-03 | `DrvValidateVersion(ULONG ulVersion)` rejecting valid registry version tokens | `opengl32.dll` immediately unloads `g7ogl.dll` | Accept `ulVersion >= 1` (reject only `0`), matching Windows `opengl32.dll` behavior across Win7/8/10. |

## 2. Loader Lock, Freestanding Linking, and Dynamic Win32/D3DKMT Resolution

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-SYS-01 | Calling `LdrLoadDll` / `LoadLibrary` inside `DllMain(DLL_PROCESS_ATTACH)` | Windows loader-lock deadlock when `opengl32.dll` loads `g7ogl.dll` | `DllMain` initializes only the private `ntdll` heap (`RtlCreateHeap`). All `gdi32.dll` and `user32.dll` imports (`SetDIBitsToDevice`, `StretchDIBits`, `GetClipBox`, `WindowFromDC`, `GetClientRect`, `D3DKMTOpenAdapterFromHdc`, `D3DKMTCreateDevice`, `D3DKMTCloseAdapter`, `D3DKMTDestroyDevice`, `D3DKMTEscape`) are resolved lazily outside `DllMain` via `LdrGetDllHandle` / `LdrLoadDll` + `LdrGetProcedureAddress`. |
| OGL-SYS-02 | Linking CRT or non-existent WDK `gdi32.lib` / `kernel32.lib` | Build fails against KITS or drags CRT DLL dependencies into `System32` | Link `/nodefaultlib` against only `ntdllp.lib`; define `_fltused = 1` and freestanding `memset`/`memcpy`/`memmove`/math helpers (`sinf`/`cosf`/`sqrtf`/`floorf`); keep stack frames `< 4 KiB`. |

## 3. Pixel Format Negotiation (`DrvDescribePixelFormat`, `DrvSetPixelFormat`)

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-PF-01 | Treating `iPixelFormat` as 0-based instead of 1-based, or returning `0` when `ppfd == NULL` | `ChoosePixelFormat` sees 0 ICD formats and falls back to GDI Generic | Always return `G7OGL_NUM_PIXEL_FORMATS` when `ppfd == NULL`; accept `1 <= iPixelFormat <= G7OGL_NUM_PIXEL_FORMATS`; reject out-of-range indices or `cjpfd < sizeof(PIXELFORMATDESCRIPTOR)` by returning `0`. |
| OGL-PF-02 | Setting `PFD_GENERIC_FORMAT` in `PIXELFORMATDESCRIPTOR.dwFlags` | Windows classifies formats as software generic rather than hardware ICD | Advertise `PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER | PFD_SWAP_COPY` (plus single-buffered and 24-bit depth + 8-bit stencil variants) with `PFD_TYPE_RGBA`, 32-bit color, and NO `PFD_GENERIC_FORMAT`. |
| OGL-PF-03 | Losing pixel format binding across `ReleaseDC`/`GetDC` calls on the same `HWND` | `DrvCreateContext` or `DrvSwapBuffers` fails to find pixel format for a newly acquired `HDC` of the same window | Track pixel-format bindings keyed by `HWND` (via `WindowFromDC(hdc)`) with fallback to `HDC` for memory/offscreen DCs, protected by an `SRWLOCK`. |

## 4. Context Handles, Thread-Local Safety, and 336-Entry `GLCLTPROCTABLE` ABI

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-CTX-01 | Truncating a 64-bit context pointer to 32-bit `DHGLRC` (`ULONG`) on x64 Windows | Upper 32 bits lost -> instant access violation in `DrvSetContext` / `DrvDeleteContext` | Maintain a synchronized handle table (`1..G7OGL_MAX_CONTEXTS`) returning non-zero 32-bit `DHGLRC` slot IDs (`0` = error). |
| OGL-CTX-02 | Single global `g_current_ctx` instead of thread-local context binding | Multi-threaded apps race or render into another thread's context | Use `opengl32.dll`'s TEB callback (`pfnSetCurrentValue` / `pfnGetCurrentValue` from `DrvSetCallbackProcs`) when registered, AND maintain a lock-protected per-thread (`GetCurrentThreadId` / `TEB->ClientId.UniqueThread`) fallback table for standalone harnesses. |
| OGL-CTX-03 | Any `NULL` slot in the 336-entry OpenGL 1.1 `GLDISPATCHTABLE` returned by `DrvSetContext` | Immediate crash inside `opengl32.dll` thunk when app invokes any unimplemented GL 1.1 entry | Populate ALL 336 entries of `GLDISPATCHTABLE` with non-NULL `APIENTRY` functions, assert `sizeof(GLDISPATCHTABLE) == OPENGL_VERSION_110_ENTRIES * sizeof(void*)` at compile time, and verify 0 NULL pointers at runtime in `verify_ogl`. |
| OGL-CTX-04 | `DrvSetContext` failing to invoke `pfnSetProcTable` callback or failing on `dhglrc == 0` | `opengl32.dll` keeps stale dispatch table | Invoke `pfnSetProcTable(&g_gl_proc_table)` when non-NULL and return `&g_gl_proc_table`; handle `DrvReleaseContext` by unbinding the calling thread cleanly. |
| OGL-CTX-05 | `DrvCreateLayerContext(hdc, iLayerPlane != 0)` returning a corrupt handle, or `DrvDeleteContext` freeing a currently-bound context without unbinding | Use-after-free on subsequent GL calls | Reject `iLayerPlane != 0` with `0`; unbind any thread referencing a context before freeing it in `DrvDeleteContext`. |
| OGL-CTX-06 | `DrvShareLists` / `DrvCopyContext` corrupting texture/VBO ownership | Double-free on context destruction | Implement reference-counted shared object tables (textures, VBOs) so `DrvShareLists` safely shares namespaces and frees objects only when the final context releases its reference; `DrvCopyContext` copies requested attribute groups cleanly. |

## 5. `DrvGetProcAddress` & OpenGL 1.2–2.1 / WGL Extensions

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-EXT-01 | `DrvGetProcAddress(NULL)` crashing or matching substrings incorrectly | Crash in GLEW/GLAD/SDL/GLFW extension loaders | Guard against `NULL`/empty names; perform exact NUL-terminated ASCII comparison across the full GL 1.2–2.1/3.0 + WGL extension table, returning `NULL` for unsupported symbols. |
| OGL-EXT-02 | `glGetString(GL_VENDOR/RENDERER/VERSION/EXTENSIONS)` returning `NULL` or inconsistent version strings | Apps crash on `strlen(glGetString(...))` or refuse to initialize | Always return valid static ASCII strings: `GL_VENDOR = "Aurora Silicon"`, `GL_RENDERER = "Glass7 Apple M3 Max G15C"`, `GL_VERSION = "2.1 Glass7 ICD"`, `GL_SHADING_LANGUAGE_VERSION = "1.20"`, and accurate extension list matching exported `DrvGetProcAddress` entries. |

## 6. OpenGL State Machine, Transforms, Geometry, Texturing & Blending

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-GL-01 | Row-major vs column-major matrix multiplication mismatch | `glOrtho`, `glFrustum`, `glTranslatef`, `glRotatef`, `glScalef`, `glMultMatrixf` produce transposed/garbled projection | Store all 4x4 matrices strictly in OpenGL column-major order (`m[col * 4 + row]`) and compute `C = A * B` as `C[col*4+row] = sum_k A[k*4+row] * B[col*4+k]`; enforce stack depth limits (`GL_STACK_OVERFLOW` / `GL_STACK_UNDERFLOW`). |
| OGL-GL-02 | Treating VBO byte offsets as raw CPU pointers when `GL_ARRAY_BUFFER` or `GL_ELEMENT_ARRAY_BUFFER` is bound | Access violation on `glVertexPointer(..., (void*)0)` / `glDrawElements(..., (void*)0)` | When `bound_array_buffer != 0`, interpret pointer as byte offset into that VBO's storage and bounds-check every vertex read; similarly for `bound_element_buffer != 0` in `glDrawElements`. |
| OGL-GL-03 | Unbounded immediate-mode vertex buffer (`glBegin`/`glEnd`) or nested `glBegin` | Stack overflow or heap corruption on large meshes | Dynamically grow heap vertex buffer with an upper cap; set `GL_INVALID_OPERATION` on nested `glBegin` or `glEnd` outside `glBegin`; support all 10 GL 1.1 primitive modes (`POINTS`, `LINES`, `LINE_STRIP`, `LINE_LOOP`, `TRIANGLES`, `TRIANGLE_STRIP`, `TRIANGLE_FAN`, `QUADS`, `QUAD_STRIP`, `POLYGON`). |
| OGL-GL-04 | Wrong NDC-to-window Y or Z convention (`[-1, 1]` vs `[0, 1]`, bottom-left origin vs top-left) | Upside-down output, clipped depth values, or broken `glScissor`/`glReadPixels` | Store backing color & depth buffers in OpenGL bottom-up order (`y = 0` is bottom row); map `x_win = vp.x + (x_ndc + 1) * 0.5 * vp.w`, `y_win = vp.y + (y_ndc + 1) * 0.5 * vp.h`, `z_win = near + (z_ndc + 1) * 0.5 * (far - near)`; clip near plane `z_clip >= -w_clip` in homogeneous clip space before divide. |
| OGL-GL-05 | `glTexImage2D` ignoring `GL_UNPACK_ALIGNMENT` (default 4) or format (`GL_RGB`, `GL_RGBA`, `GL_BGRA_EXT`, `GL_ALPHA`, `GL_LUMINANCE`) | Slanted/skewed textures or swapped RGB channels | Honor `unpack_alignment` (`1, 2, 4, 8`) row stride padding, convert all supported upload formats cleanly into internal RGBA8 texels, and support `GL_NEAREST`/`GL_LINEAR`, `GL_REPEAT`/`GL_CLAMP`/`GL_CLAMP_TO_EDGE`, and `GL_MODULATE`/`GL_REPLACE`/`GL_DECAL`/`GL_BLEND`. |
| OGL-GL-06 | Incorrect depth test (`GL_LESS` default, `glDepthMask`), alpha blending (`GL_SRC_ALPHA`, `GL_ONE_MINUS_SRC_ALPHA`, etc.), or color write mask | Wrong pixel values on overlapping transparent or depth-occluded geometry | Implement exact GL depth comparison (`NEVER`..`ALWAYS`), depth write mask, full `glBlendFunc`/`glBlendFuncSeparate`/`glBlendEquation` math with clamping to `[0, 1]`, scissor clipping, and backface culling (`GL_CCW` front default in OpenGL!). |
| OGL-GL-07 | `glReadPixels` ignoring `GL_PACK_ALIGNMENT`, format (`GL_RGBA`/`GL_RGB`/`GL_BGRA_EXT`), or out-of-bounds read rects | Heap overflow or corrupted readback | Clamp read region cleanly against framebuffer bounds and honor `pack_alignment` and pixel format conversion. |

## 7. Presentation (`DrvSwapBuffers`, `DrvSwapLayerBuffers`, `DrvPresentBuffers`) & Render3D v2 Offload

| ID | Failure Mode | Consequence | Mitigation |
|----|--------------|-------------|------------|
| OGL-PRES-01 | Channel order mismatch when presenting RGBA8 backing buffer via GDI `SetDIBitsToDevice` | Red and Blue swapped on screen | Maintain a reusable BGRA8 presentation scratch buffer (swapping R and B from RGBA8) and pass a bottom-up `BITMAPINFOHEADER` (`biHeight = +height`, `biBitCount = 32`, `biCompression = BI_RGB`) so OpenGL row 0 maps directly to the bottom of the client area. |
| OGL-PRES-02 | Window resize leaving stale backing buffer dimensions | Cropped rendering or OOB memory write | Query window client size via `WindowFromDC` + `GetClientRect` (clamped to `1..4096`) on context bind and `DrvSwapBuffers`, reallocating backing color/depth buffers safely when dimensions change. |
| OGL-PRES-03 | `D3DKMT` / Render3D v2 probe failing on XDDM or headless DC | `DrvSwapBuffers` fails completely instead of falling back to GDI | Treat D3DKMT (`D3DKMTOpenAdapterFromHdc` / `D3DKMTEscape` Render3D v2 capability query) and `PFN_PRESENTBUFFERS` as opportunistic acceleration hooks that cleanly fall back to GDI DIB presentation when unavailable. |
