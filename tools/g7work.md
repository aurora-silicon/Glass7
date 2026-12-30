# G7WORK

`G7WORK.EXE` is a small, freestanding x64 diagnostic for Windows Vista SP2 (6.0), Windows 7 SP1 (6.1), and Windows 8.1 (6.3). It performs offline functional checks of scheduler affinity execution across logical processors, display mode reporting, and GDI memory-bitmap rendering/readback.

## Scope and Non-Claims

- **CPU affinity walk**: Reads the process and system scheduler affinity masks (`GetProcessAffinityMask`), walks every bit in the process affinity mask (up to 64 logical processors in the process's group for Vista 6.0 through 8.1 compatibility), pins a suspended worker thread to each core before resume, executes a deterministic integer/memory mixing workload with a midpoint `SwitchToThread()`, and verifies `GetCurrentProcessorNumber()` before, during, and after the workload as well as the resulting 64-bit digest. Both per-core (`2000 ms`) and total walk (`10000 ms`) wall-clock budgets are enforced.
- **Display resolution check**: Queries display width, height, and color depth via `GetSystemMetrics` and `EnumDisplaySettingsA` (falling back to `GetDeviceCaps` on a memory DC only for color depth). **No screen reads** are performed (`GetDC`, `GetWindowDC`, and `GetDesktopWindow` are not imported).
- **GDI memory-bitmap check**: Creates a private 64x64 32-bpp top-down `BI_RGB` DIB section on a memory DC (`CreateCompatibleDC(NULL)`), renders distinct non-overlapping shapes with `FillRect`, `PatBlt`, `BitBlt` (`SRCCOPY`), and `MoveToEx`/`LineTo`, calls `GdiFlush`, and verifies all 4096 pixels in DIB memory plus 4 `GetPixel` spot-checks. This validates basic software/GDI functional rendering and readback only; it makes **no WDDM, Direct3D, or hardware acceleration claims**.
- **Offline operation**: Requires no network access, no Glass7 kernel driver, and no COM1 hardware. Output is emitted line-by-line to direct `\\.\COM1` (with a 4000 ms write timeout, matching `tools/g7report.c`) and also to `STDOUT` when a valid console, file, or pipe handle is attached. Pass `--no-com` (or `/nocom`) to skip opening `\\.\COM1` during offline validation.

## Build

Makefile target (using the repository's existing `CC64` and `FLAGS`):

```makefile
build/x64/G7WORK.EXE: tools/g7work.c
	mkdir -p build/x64
	$(CC64) $(FLAGS) -Wl,--entry,entry -o $@ $< -lntdll -luser32 -lgdi32 -lkernel32
```

Standalone MinGW-w64 command:

```sh
x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -ffreestanding -nostdlib \
  -Wl,--subsystem,console:6.0,--no-insert-timestamp -Wl,--entry,entry \
  -o build/x64/G7WORK.EXE tools/g7work.c -lntdll -luser32 -lgdi32 -lkernel32
```

## Output Schema and Privacy

Every run on NT 6.0-6.3 x64 emits six fixed ASCII lines terminated with CRLF (`\r\n`):

```text
[G7WORK] NT=6.1 build=7601 arch=x64 cpus=4
[G7WORK] cpu_ok=1 sys_cpus=4 proc_cpus=4 verified=4 mismatch=0 timeout=0 err=0 ms=14
[G7WORK] cpu_masks sys=000000000000000F proc=000000000000000F ok=000000000000000F
[G7WORK] display=1024x768 bpp=32 display_ok=1 gdi_mem_ok=1 gdi_px=4096 gdi_bad=0 gdi_getpx=4
[G7WORK] pass=1
[G7WORK] END
```

- **Line 1** is emitted before the affinity walk so serial capture records the guest version and CPU count even if a secondary core faults during testing.
- **CPU fields**: `cpus` is `SYSTEM_INFO.dwNumberOfProcessors`; `sys_cpus` and `proc_cpus` are popcounts of the system and process affinity masks; `verified + mismatch + timeout + err == proc_cpus` (when `GetProcessAffinityMask` succeeds); `sys`, `proc`, and `ok` are 64-bit uppercase hex masks; `ms` is walk wall time.
- **Display and GDI fields**: `display` is `WxH`, `bpp` is color depth, `display_ok` requires `W >= 640`, `H >= 480`, and `bpp >= 4`; `gdi_mem_ok` requires all GDI calls, `GdiFlush`, all `4096` DIB pixels (`gdi_bad=0`), and all `4` `GetPixel` checks (`gdi_getpx=4`) to succeed.
- **Privacy**: Emits only fixed numeric/hex diagnostic fields. Never emits hostnames, usernames, paths, command-line arguments, serial numbers, MAC/IP addresses, radio identifiers, CPU brand strings, or screen contents.

### Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | All checks passed (`cpu_ok=1`, `display_ok=1`, `gdi_mem_ok=1`). |
| `1` | One or more checks failed; full `[G7WORK]` report and `END` were emitted. |
| `3` | Unsupported OS or architecture (not Windows NT 6.0-6.3 x64). |

## Failure Modes

Documented before testing:

1. **OS/architecture mismatch**: Running on non-x64 or outside NT 6.0-6.3 exits immediately with code `3`. Using `RtlGetVersion` avoids Windows 8.1 version-shim misreporting (6.2 instead of 6.3).
2. **Affinity mask failure or empty mask**: `GetProcessAffinityMask` failing or returning `0` sets `err=1`, `cpu_ok=0`, and still runs display/GDI checks and emits `END`.
3. **Wedged or unscheduled secondary core**: Pinning the main thread directly to a broken core would hang the diagnostic. Instead, the main thread pins itself to its initial running core and supervises per-core worker threads with `WaitForSingleObject` bounded by `2000 ms` per core and `10000 ms` total; worker job slots live in static `.bss` (`jobs[64]`) so a late-waking thread can never corrupt stack memory.
4. **Processor index mismatch**: If a thread runs on a different logical processor than requested before, during, or after `SwitchToThread()`, `GetCurrentProcessorNumber() != target_cpu` increments `mismatch` and omits that bit from `ok`.
5. **Compute/register/memory corruption**: Each worker reads its seed through a `volatile` field (preventing compile-time constant folding) and executes 4096 deterministic mixing steps over a 64-byte stack array; any ALU or state error mismatches the expected 64-bit digest (`0x88FF77F5B0EFA3E1`) and increments `err`.
6. **Multi-group systems (>64 logical processors on Windows 7+)**: Vista 6.0 has no processor-group APIs; `G7WORK.EXE` intentionally uses the 64-bit group affinity APIs (`GetProcessAffinityMask`/`SetThreadAffinityMask`/`GetCurrentProcessorNumber`) so one binary works unchanged across Vista through 8.1. On >64-CPU Win7+ hosts it validates only the process's assigned group.
7. **Display query failure or headless/tiny mode**: Zero or sub-VGA resolution (`< 640x480`) or `< 4 bpp` sets `display_ok=0` without aborting the GDI memory-bitmap test.
8. **GDI object creation, drawing, or flush failure**: Any null handle, `SelectObject` error, failed draw call, or failed `GdiFlush` cleans up all allocated GDI handles without leaks and sets `gdi_mem_ok=0`.
9. **Color channel order, alpha noise, or GDI readback bugs**: Distinct non-zero R/G/B bytes detect channel swaps or uninitialized zero buffers; DIB reads mask out the unused top byte (`& 0x00FFFFFF`); both full 4096-pixel DIB readback and `GetPixel` API readback are required.
10. **Serial or stdout transport failure**: Missing COM1, `SetCommTimeouts` failure, or a `WriteFile` timeout (`4000 ms`) closes COM1 cleanly without hanging or failing the diagnostic exit code; invalid or failing `STDOUT` is likewise ignored safely.
11. **Freestanding/toolchain regressions**: Implicit `memset`/`memcpy`, stack probes (`___chkstk_ms`), `libgcc` helpers (`__popcountdi2`), CRT DLL imports, post-Vista APIs (such as `GetCurrentProcessorNumberEx`), or screen-read APIs (`GetDC`) are caught by `-nostdlib` linking and static PE import/disassembly inspection.

## Verification Scope

Local verification with MinGW-w64 covers cross-compilation (`-Wall -Wextra -Werror -ffreestanding -nostdlib`), PE header/subsystem (`6.0`) and import-table auditing, disassembly inspection (verifying no CRT/libgcc calls, small stack frames, and non-folded worker loop), string privacy auditing, and independent golden-digest verification. On-device Vista SP2 through Windows 8.1 x64 runs are executed separately on target hardware.
