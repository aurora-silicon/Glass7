# Glass7 WinPE Bridge Test (`tools/pebridge`) Failure Modes

Documented prior to implementing `g7pebridge.c`, `build_pebridge_iso.py`,
`verify_pebridge_qemu.py`, and running isolated or end-to-end checks (per
workspace `AGENTS.md`).

Scope: Build and verify an independent, BIOS-bootable Windows 7 SP1 x64 WinPE
ISO (`pebridge/win7/boot.iso`) from fresh local copies of `early/win7/boot.iso`
and `payload1/G7LAB`, using ONLY standard supported Windows guest test signing
(`bcdedit /store ... /set <osloader> testsigning on`) applied via a disposable
offline QEMU WinPE guest, invoking `G7CTL.EXE start` from its directory,
`G7SMC.EXE /probe` (when bridge starts), `G7REPORT.EXE` on completion even when
COM1 is absent, and fixed user-mode CPUID `0x4f473750` subleaf `7601` *after*
the bridge/report run completes.

---

## FM-01: In-place mutation of parent inputs or cross-directory writes

- **Failure**: Modifying `../early/win7/boot.iso`, `../payload1/G7LAB`, or any
  path outside the owned directories (`records/.../pebridge/` and
  `Glass7/tools/pebridge/`), or leaking private key material into staged inputs
  or outputs.
- **Guardrail**:
  - Copy source ISO and `G7LAB` into `pebridge/inputs/` first; treat parent
    directories strictly read-only and compare source SHA-256 hashes before and
    after the build.
  - Reject output paths inside any Git repository for generated ISOs/receipts.
  - Audit copied `G7LAB` and final staged tree for zero private key extensions
    (`*.key`, `*.pfx`, `*.p12`, `*.pvk`) or PEM `PRIVATE KEY` headers.

## FM-02: Signing policy weakening or host modifications

- **Failure**: Enabling `nointegritychecks`, `DDISABLE_INTEGRITY_CHECKS`,
  hand-editing BCD binary bytes on macOS instead of running Windows `bcdedit`,
  or modifying host OS certificates/configuration.
- **Guardrail**:
  - Enable test signing solely via genuine Windows 7 `bcdedit.exe` running in a
    disposable offline QEMU TCG WinPE guest (`-nic none`, read-only prep ISO,
    disposable scratch FAT disk, no host storage).
  - Verify via both captured `bcdedit /enum all` output AND offline `hivexsh`
    inspection of the resulting `boot/bcd` that:
    - Element `16000049` (`testsigning`) is `01` on the default OS loader
      `{7619dcc9-fafe-11d9-b411-000476eba25f}`.
    - Element `16000048` (`nointegritychecks`) is absent across every BCD
      object.
  - Inside live QEMU verification, query `NtQuerySystemInformation(0x67)`
    (`SystemCodeIntegrityInformation`) and assert BOTH
    `CODEINTEGRITY_OPTION_ENABLED (0x01)` and
    `CODEINTEGRITY_OPTION_TESTSIGN (0x02)` are set.

## FM-03: Wrong BCD object GUID or unflushed/corrupt BCD scratch disk

- **Failure**: Setting `testsigning on` on `{bootmgr}` instead of the WinPE OS
  loader entry `{7619dcc9-fafe-11d9-b411-000476eba25f}`, or terminating QEMU
  before Windows flushes the FAT scratch volume containing the modified `BCD`.
- **Guardrail**:
  - Confirm `{bootmgr}` element `23000003` (`default`) points to
    `{7619dcc9-fafe-11d9-b411-000476eba25f}` before editing.
  - Run `bcdedit /store <drv>:\BCD_WORK\BCD /set {7619dcc9-fafe-11d9-b411-000476eba25f} testsigning on`,
    verify with `bcdedit /store <drv>:\BCD_WORK\BCD /enum {7619dcc9-fafe-11d9-b411-000476eba25f}`,
    and exit cleanly via `wpeutil shutdown`, waiting for QEMU process exit so
    Windows flushes and unmounts the scratch FAT volume cleanly.
  - Validate the extracted `BCD` hive opens cleanly with `hivexsh` and contains
    the expected `16000049` element.

## FM-04: Missing `certutil.exe` in WinPE or runtime vs boot-time Root store visibility

- **Failure**: Windows 7 SP1 x64 `boot.wim` index 2 does not ship
  `certutil.exe`, so `install-guest-testsign.cmd` cannot run in WinPE. Even
  when installing via `crypt32.dll`, `glass7-testsign.cer` might be tampered,
  installed into only one store (`Root` without `TrustedPublisher`), or not
  seen by `ci.dll` if `ci.dll` requires pre-boot registry presence.
- **Guardrail**:
  - `g7pebridge.exe` loads `crypt32.dll` (confirmed present in `boot.wim`),
    reads `X:\G7LAB\cert\glass7-testsign.cer`, computes its SHA-1 thumbprint
    via `CertGetCertificateContextProperty(CERT_SHA1_HASH_PROP_ID)`, verifies
    exact match against `CERT_SHA1=` in `X:\G7LAB\cert\thumbprints.txt`,
    checks `CertVerifyTimeValidity`, and installs the public cert into BOTH
    `LocalMachine\Root` and `LocalMachine\TrustedPublisher`.
  - Verify empirically in offline QEMU whether runtime `CertOpenStore`
    installation satisfies Windows 7 SP1 x64 `ci.dll` during `G7CTL.EXE start`
    (no `ERROR_INVALID_IMAGE_HASH = 577`). If `ci.dll` caches `Root` before
    user mode, also pre-install the public cert into the copied WinPE offline
    `SOFTWARE` hive using Windows APIs in the disposable QEMU guest.

## FM-05: Unpatched Win7 SP1 (`6.1.7601.17514`) KMCS rejection of `G7.SYS` or guest clock skew

- **Failure**: `payload1/G7LAB/G7.SYS` is dual-signed (index 0 SHA-1 + page
  hashes, index 1 SHA-256 + page hashes) under a `sha256WithRSAEncryption`
  self-signed certificate valid `Dec 29 20:36:28 2026 GMT .. Jan 28 20:36:28 2027 GMT`.
  Unpatched Win7 SP1 `ci.dll` (without KB3033929) or a guest clock outside the
  validity window could reject `G7.SYS` with `ERROR_INVALID_IMAGE_HASH` (`577`).
- **Guardrail**:
  - Run BOTH a **negative control** (stock BCD without `testsigning on`,
    confirming `G7CTL.EXE start` returns `error=577` `hint=kmcs-signature-required`)
    AND the **positive E2E test** (`bcdedit` `testsigning on` + cert installed)
    under offline QEMU TCG.
  - Assert that in the positive E2E test, `G7CTL.EXE start` does NOT return
    `error=577`, proving KMCS accepted `G7.SYS` and executed `DriverEntry` up
    to the expected missing-J516c-ROM refusal (`STATUS_NO_SUCH_DEVICE`).
  - Log `cert_time` validity status cleanly on COM1; if unpatched Win7 SP1
    `ci.dll` rejects the signature/cert digest, report the exact failure
    honestly without any signing bypass.

## FM-06: Wrong working directory or missing side-by-side `G7.SYS`

- **Failure**: `G7CTL.EXE` looks for `G7.SYS` next to `G7CTL.EXE` (or in
  `\X64\G7.SYS` / `\AMD64\G7.SYS`). Splitting `G7CTL.EXE` from `G7.SYS` or
  pre-populating `System32\drivers\G7.SYS` causes `driver=missing` or
  `copy=refused error=80` (`ERROR_FILE_EXISTS`).
- **Guardrail**:
  - Inject the complete copied `G7LAB` tree intact at `/G7LAB` in `boot.wim`
    index 2; verify `/Windows/System32/drivers/G7.SYS` is NOT pre-populated.
  - Launch `X:\G7LAB\G7CTL.EXE start`, `X:\G7LAB\G7SMC.EXE /probe`, and
    `X:\G7LAB\G7REPORT.EXE` with `lpCurrentDirectory = "X:\G7LAB"`.

## FM-07: Early CPUID `0x4f473750` or COM1 wait blocking bridge/report execution

- **Failure**:
  - Emitting CPUID `0x4f473750` subleaf `7601` *before* `G7CTL.EXE start` and
    `G7REPORT.EXE` triggers the parent's `guard7.py` to terminate the J516c
    session 3 seconds later before `G7REPORT.EXE` emits `0x4f473753` (SMC) and
    `0x4f473754` (trackpad) firmware markers.
  - Waiting on `wpeinit.exe` / `\\.\COM1` *before* running `G7CTL.EXE start`
    and `G7REPORT.EXE` stalls or fails when COM1 is absent on J516c.
  - Exiting `g7pebridge.exe` immediately causes `winpeshl.exe` to reboot WinPE.
- **Guardrail**:
  - Execute cert install -> `G7CTL.EXE start` -> (if started: `G7SMC.EXE /probe`)
    -> `G7REPORT.EXE` **immediately**, without blocking on COM1 or `wpeinit.exe`
    (launch `wpeinit.exe` asynchronously in background only if COM1 is absent).
  - After `G7REPORT.EXE` completes, wait up to a short bounded window (max 45s
    or 3s after `wpeinit.exe` exits, whichever comes first) ONLY if COM1 is not
    yet open so sanitized diagnostics can be transmitted if COM1 enumerates; if
    COM1 appeared after the first `G7REPORT.EXE`, emit sanitized `[G7PEB]`
    diagnostics first and run `G7REPORT.EXE` once more so `[G7LAB] ...` +
    `[G7LAB] END` also appear on COM1.
  - Execute fixed user-mode CPUID `0x4f473750` subleaf `7601` **strictly AFTER**
    `G7CTL.EXE`, `G7SMC.EXE` (when applicable), and `G7REPORT.EXE` complete,
    then hold the console open (`Sleep`) so WinPE does not reboot.
  - Verify BOTH COM1-attached and COM1-absent (`-serial none`) QEMU boots!

## FM-08: Child hang, non-sanitized output leakage, or `G7REPORT.EXE` WinPE exit code

- **Failure**:
  - A child tool hangs indefinitely and prevents `G7REPORT.EXE` or CPUID
    `0x4f473750` from running.
  - Forwarding arbitrary stdout/paths/hostnames onto COM1 leaks identifiers.
  - In WinPE, `GetShellWindow()` is always `NULL`, so `G7REPORT.EXE` returns
    exit code `1` even when `identity=1`, `smc=1`, and `trackpad=1`.
- **Guardrail**:
  - Enforce bounded per-child timeouts (`G7CTL`: 30s, `G7SMC /probe`: 25s,
    `G7REPORT`: 45s) and terminate hung children with a sanitized timeout flag.
  - Parse `G7CTL.EXE` captured stdout through a strict fixed-token allowlist
    (`bridge=ready`, `copy=refused`, `create=refused`, `start=refused`,
    `driver=missing`, `driver=arch-mismatch`, `scm=unavailable`,
    `cleanup=complete`, `cleanup=refused`, `cleanup=file-retained`, numeric
    `error=<digits>`, fixed `hint=<token>`). Never forward raw text or paths.
  - Treat `G7REPORT.EXE` exit code as an informational metric (`report_rc=<n>`)
    rather than aborting post-report CPUID `0x4f473750` subleaf `7601`.

## FM-09: BIOS El Torito ISO structure or WIM boot index corruption

- **Failure**: Leaving `boot/bootfix.bin` (keypress stall), using wrong
  `-boot-load-size` (must be 8 for 4096-byte Win7 `etfsboot.com`), injecting
  into WIM index 1 instead of Boot Index 2, or dropping `Boot Index: 2`.
- **Guardrail**:
  - Assert `boot/etfsboot.com` is 4096 bytes (`load_size=8`), `bootfix.bin` and
    `efi/` are absent, and `wimlib-imagex info` confirms `Boot Index: 2`
    (`6.1.7601` x64) before and after `wimlib-imagex update`.
  - Verify final ISO El Torito catalog via `xorriso -report_el_torito plain`
    and boot under offline QEMU TCG.

## FM-10: Missing CRT/DLL dependencies or freestanding compiler intrinsics

- **Failure**: Linking against MinGW CRT pulls in missing DLLs in WinPE, or
  `-Os` emits implicit `memset`/`memcpy` calls not satisfied under `-nostdlib`.
- **Guardrail**:
  - Compile `g7pebridge.c` with `-ffreestanding -nostdlib -fno-builtin
    -fno-tree-loop-distribute-patterns -Wl,--subsystem,console:6.0,--entry,entry`
    linking only `-lkernel32` (loading `ntdll.dll`, `advapi32.dll`,
    `crypt32.dll`, `user32.dll` dynamically via `GetModuleHandleA`/`LoadLibraryA`,
    all confirmed present in `boot.wim` index 2).
  - Verify compiled PE imports (`objdump -p`) contain ONLY `KERNEL32.dll`, and
    binary contains CPUID `0x4f473750` (`\x50\x37\x47\x4f`) + `0f a2`.
