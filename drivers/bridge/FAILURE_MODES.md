# Glass7 AMD64 NT 6.0-6.3 Kernel Bridge Failure Modes

Documented before writing implementation or test code, per workspace rules
(`AGENTS.md`). Covers the native AMD64 NT 6.0-6.3 unified Glass7 kernel bridge
(`G7.SYS`, device `\\.\Glass7`, service `G7`), shared ABI headers (`include/gxp.h`,
`include/gxp_boards.h`, `include/gxp_os.h`), peer-exposed bridge ABIs
(`drivers/bridge/wifi_abi.h`, `drivers/bridge/panel_abi.h`), private kernel
backends (`drivers/bridge/wifi_kernel.c`, `drivers/bridge/panel_kernel.c`), and
the demand-start service controller (`G7CTL.EXE`).

Hardware target: validated J516c (`chip == 0x6031`, `board == 0x46`) AuroraCsm
`GXP1` BIOS descriptor (`0x000FD080`, banner at `0x000FE000`), `G9SM` read-only
SMC (`0x000FD000`), `G9TP` trackpad (`0x000FD040`), `G9WB` Wi-Fi control
(`0x000FD070` + ports `0x5040..0x504C`), and `DXP1` DCP panel
(`0x50D0..0x50DC`). Tight scope with zero graphics dependencies.

---

## 1. PE32+ AMD64 NT 6.0-6.3 Kernel Loader & Toolchain Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-PE01 | Missing `-D_AMD64_=1` misaligns `IO_STACK_LOCATION` in MinGW `ddk/wdm.h` (`pshpack4.h`), causing an immediate bugcheck on the first IRP. | Compile with `-D_AMD64_=1 -D_WIN32_WINNT=0x0600 -DWINVER=0x0600 -DNTDDI_VERSION=0x06000000 -DNTDDI_WINVISTA=0x06000000`; enforce compile-time assertions for `sizeof(IO_STACK_LOCATION) == 72`, `OutputBufferLength == 8`, `InputBufferLength == 16`, `IoControlCode == 24`, `DeviceObject == 40`, `FileObject == 48`. |
| B-PE02 | Stack red-zone use or FPU/MMX/SSE/AVX instructions in Ring-0 code corrupting user vector state or faulting under interrupts/APCs. | Compile all kernel units with `-mno-red-zone -mgeneral-regs-only -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns` and audit `objdump -d` of `G7.SYS` for zero `xmm*`/`ymm*`/`zmm*`/`mm*`/x87 instructions. |
| B-PE03 | Invalid PE32+ headers for NT 6.0-6.3 loader: zero/invalid CheckSum, stripped or empty `.reloc` (DIR64), missing/invalid `.pdata` (`UNWIND_INFO` v1), W+X sections, non-zero timestamp, `HIGH_ENTROPY_VA` on Vista/7, or `TSAWARE` on `.SYS`. | Link `G7.SYS` with `native:6.0`, OS/Subsystem `6.0`, `--entry,DriverEntry`, `--enable-reloc-section`, `--no-insert-timestamp`, `--nxcompat`, `--dynamicbase`, `--disable-high-entropy-va`, `--disable-tsaware`, emit a genuine `DIR64` relocation anchor, keep default `.pdata` unwind tables, and verify real signed loading, imports, and PE32+ header invariants via `tools/lab/imports.py`, `tools/pebridge/verify_pebridge_qemu.py`, `tools/lab/receipt.py`, and `drivers/bridge/e2e_host_test.c`. |
| B-PE04 | Unapproved or post-Vista imports: CRT (`msvcrt`), user-mode DLLs in `G7.SYS`, `___chkstk_ms`, ordinal imports, delay imports, or NT 6.1+ kernel/Win32 exports. | Link freestanding (`-nostdlib`), keep all kernel stack frames well below 4 KiB, and audit every import in `G7.SYS` and `G7CTL.EXE` against strict NT 6.0 AMD64 allowlists. |
| B-PE05 | Ring-3 port I/O (`in`/`out`/`ins`/`outs`) accidentally present in `G7CTL.EXE`. | Compile `G7CTL.EXE` strictly against Win32 user-mode APIs with zero inline port I/O, and verify imports and execution via `tools/lab/imports.py`, `tools/pebridge/verify_pebridge_qemu.py`, `tools/lab/receipt.py`, and `drivers/bridge/e2e_host_test.c`. |
| B-PE06 | Non-deterministic builds producing varying SHA-256 hashes across identical rebuilds. | Pass `--no-insert-timestamp` and verify clean temporary-directory rebuild produces byte-identical SHA-256 for `G7.SYS` and `G7CTL.EXE`. |
| B-PE07 | Accidental build or runtime dependency on GlassXP or Glass9x repositories. | Keep `include/` and `drivers/bridge/` fully self-contained; invoke `make -C drivers/bridge` without referencing GlassXP/Glass9x paths; verify zero GlassXP/Glass9x include/path references. |

---

## 2. OS Version & Architecture Gate Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-OS01 | Admitting NT 5.x (Win2K, XP, XP x64), NT 6.4+, or NT 10.0+ (Win10/11) in `G7.SYS`. | `DriverEntry` calls `RtlGetVersion` (`RTL_OSVERSIONINFOEXW`) and requires `dwMajorVersion == 6`, `dwMinorVersion <= 3`, `wProductType == VER_NT_WORKSTATION`, and valid release build floor (`6000..6999` for 6.0, `7600..7999` for 6.1, `9200..9599` for 6.2, `9600..9999` for 6.3). Rejects all others with `STATUS_NOT_SUPPORTED` before `MmMapIoSpace`. |
| B-OS02 | Admitting Windows Server 2008 / 2008 R2 / 2012 / 2012 R2 (`VER_NT_SERVER` or `VER_NT_DOMAIN_CONTROLLER`). | Both `DriverEntry` and `include/gxp_os.h` explicitly require `wProductType == VER_NT_WORKSTATION` and fail closed on server/domain-controller builds. |
| B-OS03 | `GetVersionExA` lying on unmanifested binaries: returning `6.2.9200` on Windows 8.1 (6.3) AND on Windows 10/11 (10.0), causing false admission of Windows 10/11. | `include/gxp_os.h` dynamically resolves `ntdll.dll!RtlGetVersion` (`OSVERSIONINFOEXW`-layout struct) first, falling back to `GetVersionExA` only if unavailable. Host E2E tests explicitly verify Win8.1 is reported as `6.3.9600` and Win10/11 is rejected even when `GetVersionExA` spoofs `6.2.9200`. |
| B-OS04 | Running on non-AMD64 architecture or staging a wrong-architecture/non-native PE as `G7.SYS`. | `gxp_os_query` requires `PROCESSOR_ARCHITECTURE_AMD64 (9)` via `GetNativeSystemInfo`/`GetSystemInfo`. `G7CTL.EXE` parses the candidate `G7.SYS` PE32+ header before copying and requires `Machine == 0x8664`, `Magic == 0x020B`, `Subsystem == 1 (NATIVE)`, `SubsystemVersion == 6.0`. |

---

## 3. Hardware Admission, Access Control & Lifecycle Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-AD01 | Generic PC, wrong board/chip, missing/corrupt AuroraCsm banner (`0xFE000`), invalid `GXP1` signature/version/size/reserved/caps/checksum (`0xFD080`), or `MmMapIoSpace` failure. | `identify()` validates exact NUL-terminated banner `"Aurora CSM Legacy BIOS v1.0"`, `GXP1` magic `0x31505847`, version `1`, size `32`, `GxpBridgeBoard(0x6031, 0x46)`, non-zero known capability mask `(caps & ~15) == 0`, zero reserved word, and 32-bit additive checksum `== 0`. Refuses with `STATUS_NO_SUCH_DEVICE` and immediately unmaps ROM. |
| B-AD02 | Partial `DriverEntry` failure leaking mapped I/O space, device object, or symbolic link. | Clean up in strict reverse order: `IoCreateDevice` failure unmaps ROM; `IoCreateSymbolicLink` failure deletes device and unmaps ROM. Verified via host E2E allocation/mapping balance counters. |
| B-AD03 | Non-administrator, UAC non-elevated split-token admin, NULL subject token, secondary device path (`FileName.Length != 0`), or `RelatedFileObject != NULL` opening `\\.\Glass7`. | `IoCreateDevice` sets `FILE_DEVICE_SECURE_OPEN`. `IRP_MJ_CREATE` checks `FileName.Length == 0`, `RelatedFileObject == NULL`, and `SeCaptureSubjectContext` + null-checked `SeQuerySubjectContextToken` + `SeTokenIsAdmin` (which returns `FALSE` for UAC filtered tokens), returning `STATUS_ACCESS_DENIED`. |
| B-AD04 | Elevated IRQL (`!= PASSIVE_LEVEL`), NULL `FileObject`, or post-`IRP_MJ_CLEANUP` handle reuse (`FsContext == NULL`). | `dispatch()` rejects `KeGetCurrentIrql() != PASSIVE_LEVEL` (`STATUS_INVALID_DEVICE_STATE`) and `!file` (`STATUS_INVALID_PARAMETER`). `IRP_MJ_CLEANUP` clears `file->FsContext = NULL`; `control()` requires `file->FsContext == b`. |
| B-AD05 | Graphics leakage or false GPU advertisement in tight-scope Glass7 bridge. | Zero graphics code/headers compiled into `G7.SYS`. `identify()` masks `GXP_CAP_GPU` out of `info.capabilities` (`fields[5] & ~GXP_CAP_GPU`) while still admitting real AuroraCsm `GXP1` descriptors that set bit 3. `GXP_IOCTL_GPU` always scrubs input and returns `STATUS_NOT_SUPPORTED`. |
| B-AD06 | Raw hardware access, arbitrary port/memory interfaces, or `METHOD_BUFFERED` reply length overflow (`bytes > OutputBufferLength`). | Expose only typed `METHOD_BUFFERED` IOCTLs with fixed hardcoded ROM window (`0xFD000..0xFEFFF`) and fixed hardcoded Ring-0 ports (`0x5040..0x504C`, `0x50D0..0x50DC`). Guard `bytes > OutputBufferLength` -> `STATUS_INTERNAL_ERROR` with `Information = 0`. |
| B-AD07 | Stale static backend state on reload or missing `GxpWifiClose()` during `unload()`. | Call `GxpWifiClose()` and `GxpPanelClose()` in both `DriverEntry()` (before exposing symbolic link) and `unload()` (after deleting symbolic link, before unmapping ROM and deleting device). |
| B-AD08 | Cross-service interference when one client handle closes. | Independent `b->wifi` and `b->panel` owners under single `b->lock` mutex. `IRP_MJ_CLEANUP` releases only services owned by that `file` without affecting the other service or read-only telemetry clients. |

---

## 4. SMC & Trackpad Telemetry Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-TM01 | Unoffered `GXP_CAP_SMC`/`GXP_CAP_TRACKPAD`, wrong output buffer size, or non-zero input size. | Require `in == 0` (`STATUS_INVALID_PARAMETER`), capability bit set (`STATUS_NOT_SUPPORTED`), and exact `out == 32` (SMC) or `out == 16` (trackpad) (`STATUS_INFO_LENGTH_MISMATCH`). |
| B-TM02 | SMC write path or accepting unstable/odd/zero/corrupt `G9SM` record. | Strictly read-only `GXP_READ(0x800)` mapping; never writes ROM or SMC ports. Bounded 8-retry seqlock requires `seq != 0`, `(seq & 1) == 0`, unchanged `seq` and header word across copy, `magic == "G9SM"`, `(header & 0xfc00ffff) == 0x2001`, and `reserved == 0`. Returns `STATUS_DEVICE_DATA_ERROR` on invalid fields or `STATUS_DEVICE_NOT_READY` if unstable. |
| B-TM03 | Trackpad counter wraparound (`0`, odd, `0xFFFFFFFF -> 0`) falsely rejected or corrupt `G9TP` accepted. | Accept any 32-bit `seq` (including `0` and odd) provided `seq` and header word remain stable across copy. Validate `magic == "G9TP"`, `(header & 0xfffeffff) == 0x1001`, `reserved == 0`. |
| B-TM04 | Infinite loop on persistently torn ROM snapshot. | Cap retries at 8 and fail closed with `STATUS_DEVICE_NOT_READY` and `*done = 0`. |

---

## 5. Wi-Fi Control (`G9WB`) & Credential Clearing Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-WF01 | Missing `GXP_CAP_WIFI`, missing BIOS `0xFD070 == "G9WB"`, or offline live port `0x5040 != "G9WB"`. | Gate `GXP_CAP_WIFI` + `word(rom + 0x70) == 0x42573947` centrally in `bridge.c` (`STATUS_NOT_SUPPORTED`), and check `IN32(0x5040) == 0x42573947` before every hardware access in `wifi_kernel.c` (`STATUS_DEVICE_NOT_READY`). |
| B-WF02 | Passphrase lingering in `METHOD_BUFFERED` `SystemBuffer` or kernel stack on any success or error path. | `wifi_kernel.c` packs passphrase words, scrubs `SystemBuffer` before any port I/O, scrubs each word as written to `0x5044`, and scrubs local arrays before return. `bridge.c` additionally scrubs `(PUCHAR)buf + keep` for `in - keep` bytes on **every** `GXP_IOCTL_WIFI` exit path (including `STATUS_NOT_SUPPORTED` and `STATUS_SHARING_VIOLATION`). |
| B-WF03 | Malformed request length, ABI version/size/reserved, invalid `op`/row/generation/passphrase chars, overlapping `SEND`, or corrupt `POLL` metadata/length. | Validate exact `input == 96`, `version == 1`, `size == 96`, `reserved == 0`, zero unused fields, `op` in `4..7`, `JOIN` printable ASCII `[0x20..0x7E]` length `0` or `8..63` with zero trailing bytes, `y >= 1`, `x < 512`, non-overlapping `SEND` (`STATUS_DEVICE_BUSY`), `seq` not `0`/`0xFFFFFFFF`, `POLL` total `== 6432`, matching magic/seq/kind (`2`/`3`), and forced NUL termination. |
| B-WF04 | Failed or malformed Wi-Fi IOCTL hijacking an unclaimed `b->wifi` owner slot. | Assign `b->wifi = file` only when `GxpWifi(...)` returns `NT_SUCCESS(status)`. |
| B-WF05 | Kernel polling blocking `PASSIVE_LEVEL` / central bridge mutex. | Execute at most one `IN32(0x5048)` per `POLL` IOCTL; return `GXP_WIFI_POLL_PENDING` immediately when `0`. Stream 6400 reply bytes directly into `SystemBuffer` (zero large stack buffers). |
| B-WF06 | Handle cleanup or driver unload leaving `G9WB` in active/filling state. | `GxpWifiClose()` aborts port (`OUT32(0x5040, MAGIC); OUT32(0x5048, 0)`) when `g_wifi.pending` and port is live, without issuing `OP_DISCONNECT`, and zeroes `g_wifi`. |

---

## 6. DCP Panel Control (`DXP1`) Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-PN01 | Non-J516c board or absent/non-live `DXP1` (`0x50D0 != "DXP1"`) permitting writes. | Enforce `GxpPanelBoard(chip, board)` in `bridge.c` and re-validate live `0x50D0 == 0x31505844` before every read/write in `panel_kernel.c`. Zero writes to `0x50DC` unless live, valid rate, and `hw_status == 0`. |
| B-PN02 | Torn `DXP1` snapshot or out-of-range refresh rate (`0` or `>1000`) / nits (`>4000`) treated as `LIVE`. | Re-read `0x50D0` after reading `0x50D4`/`0x50D8`/`0x50DC`; discard data if magic changed. Flag out-of-range values with `GXP_PANEL_FLAG_DATA_INVALID` and withhold `GXP_PANEL_FLAG_LIVE`; allow `nits == 0` as valid unavailable brightness. |
| B-PN03 | Writing when `BUSY`/`FAILURE`/`ABSENT`/malformed status or writing illegal step values. | Only write `GXP_PANEL_STEP_UP (1)` or `GXP_PANEL_STEP_DOWN (2)` to `0x50DC`, only when `LIVE` and `hw_status == 0`. Return `STATUS_DEVICE_BUSY`, `STATUS_IO_DEVICE_ERROR`, `STATUS_NO_SUCH_DEVICE`, or `STATUS_DEVICE_DATA_ERROR` with zero port writes otherwise. |
| B-PN04 | Concurrent writers or invalid step hijacking unclaimed `b->panel` / blocking read-only readers. | Enforce exclusive `b->panel` only on `GXP_IOCTL_PANEL_STEP` (assigned only on `NT_SUCCESS`), keeping read-only `GXP_IOCTL_PANEL_STATUS` open to readers. |
| B-PN05 | Handle cleanup or unload writing brightness. | `GxpPanelClose()` only zeroes kernel tracking state; never writes `0x50DC`. |

---

## 7. Service Controller (`G7CTL.EXE`) & Diagnostics Failure Modes

| ID | Failure Mode | Required Mitigation & Verification |
| --- | --- | --- |
| B-CT01 | Overwriting pre-existing `System32\drivers\G7.SYS` or taking over/deleting a foreign service named `G7`. | Use `CopyFileA(src, dst, TRUE)` (fail if exists). On `stop`, verify exact `SERVICE_KERNEL_DRIVER`, `SERVICE_DEMAND_START`, `System32\drivers\G7.SYS`, `"Glass7 NT6 firmware bridge"`, and byte-identical `G7.SYS` before stopping/deleting. |
| B-CT02 | Leaking `G7.SYS` or SCM service `G7` after failed attribute clear, service creation, start refusal, or `probe`. | Roll back `G7.SYS` on `SetFileAttributesA` / `CreateServiceA` failure; stop/delete service and delete `G7.SYS` on `StartServiceA` failure, `inspect()` failure, or `probe` completion. |
| B-CT03 | Ambiguous installation failures on NT 6.0-6.3 (UAC split token, KMCS unsigned rejection, hardware refusal, service collision). | Emit clear privacy-safe `key=value` diagnostics mapping `ERROR_ACCESS_DENIED (5)`, `ERROR_INVALID_IMAGE_HASH (577)`, `ERROR_DRIVER_BLOCKED (1275)`, `ERROR_BAD_UNIT (20)` / `ERROR_NO_SUCH_DEVICE (433)`, `ERROR_NOT_SUPPORTED (50)`, `ERROR_SERVICE_EXISTS (1073)`, and `ERROR_SERVICE_MARKED_FOR_DELETE (1072)`. Return exit `3` only on explicit missing-hardware refusal in `probe` after full cleanup. |
| B-CT04 | Attempting any OS signing bypass or loading drivers on the build host. | Zero signing bypass code, zero BCD/policy modification, zero signing logic (parent handles signing). |
| B-CT05 | Leaking hostnames, user names, full local paths, or credentials in output. | Emit strictly fixed ASCII `key=value` diagnostic tokens with numeric codes and ABI metadata only. |
| B-CT06 | `make -C drivers/bridge clean` deleting peer files in `build/x64/`. | Delete only bridge-owned targets (`G7.SYS`, `G7CTL.EXE`, `bridge-obj/`). |

---

## 8. Qualification Boundaries (Honest Scope)

- **Verified by this deliverable**:
  - Clean freestanding AMD64 NT 6.0-6.3 cross-build of `build/x64/G7.SYS` and `build/x64/G7CTL.EXE` via `make -C drivers/bridge`.
  - Host-emulated end-to-end execution of verbatim `bridge.c`, `wifi_kernel.c`, `panel_kernel.c`, and `ctl.c` via `drivers/bridge/e2e_host_test.c` (`make -C drivers/bridge test`) exercising every kernel/security/rollback failure mode above plus PE32+ header checks.
  - Cross-OS import resolution (`tools/lab/imports.py`), QEMU WinPE signed-driver boot E2E (`tools/pebridge/verify_pebridge_qemu.py`), and on-device Vista SP2 / Windows 7 SP1 / Windows 8.1 x64 E2E receipts (`tools/lab/receipt.py`).
- **Unverified / out of scope here**:
  - Driver code signing / catalog generation (handled by parent).
  - Live kernel loading, SCM installation, or hardware execution on Vista / Windows 7 / Windows 8.1 x64 or physical J516c hardware.
  - Export audit against original Windows Vista / 7 / 8.1 x64 media (no Windows media accessed).
