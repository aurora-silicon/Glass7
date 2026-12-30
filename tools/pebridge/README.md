# Glass7 NT 6 x64 WinPE Signed Bridge Test (`tools/pebridge`)

Reusable offline host tools for authoring and verifying an independent
BIOS-bootable NT 6 x64 WinPE ISO (`pebridge/win7/boot.iso`) that
exercises the local test-signed Glass7 kernel bridge (`G7.SYS`, `G7CTL.EXE`,
`G7SMC.EXE`, `G7REPORT.EXE`) under standard supported Windows guest Test
Signing (`bcdedit /set ... testsigning on`).

All verification in `verify_pebridge_qemu.py` is **host emulation (QEMU TCG)**.
Cross-building `g7pebridge.exe` is a **cross-build**. Neither replaces
**on-device J516c** bring-up runs.

## Contents

- `FAILURE_MODES.md`: Pre-implementation failure modes and guardrails.
- `g7pebridge.c`: Freestanding x64 WinPE launcher (`-nostdlib`, `kernel32.dll`
  static import only, dynamic `ntdll`/`advapi32`/`crypt32`/`user32`):
  1. Verifies NT 6.x x64 WinPE and queries live kernel Code Integrity
     options (`NtQuerySystemInformation(0x67)`).
  2. Verifies `X:\G7LAB\cert\glass7-testsign.cer` SHA-1 against
     `X:\G7LAB\cert\thumbprints.txt` and installs it into `LocalMachine\Root`
     and `LocalMachine\TrustedPublisher` via `crypt32.dll`.
  3. Invokes `X:\G7LAB\G7CTL.EXE start` from `X:\G7LAB` (and `G7SMC.EXE /probe`
     when `G7CTL.EXE start` succeeds).
  4. Invokes `X:\G7LAB\G7REPORT.EXE` unconditionally (even if COM1 is absent,
     so `G7REPORT.EXE`'s CPUID firmware markers `0x4f473753` SMC and
     `0x4f473754` trackpad still fire).
  5. After completion (and a bounded `wpeinit.exe` wait if COM1 was not yet
     bound, re-running `G7REPORT.EXE` once if COM1 comes up), emits fixed
     user-mode CPUID leaf `0x4f473750` subleaf equal to the Windows build, calls `G7CTL.EXE stop`
     if the bridge was started, paints a persistent visible console banner, and
     flushes sanitized `[G7PEB]` lines to COM1 if present.
- `build_pebridge_iso.py`: Creates fresh local copies of `early/win7/boot.iso`
  and `bundle/G7LAB`, enables `testsigning on` on the copied `boot/bcd` ONLY
  via genuine Windows `bcdedit.exe` inside a disposable offline QEMU WinPE
  guest, injects `/G7LAB`, `/Windows/System32/g7pebridge.exe`, and
  `/Windows/System32/winpeshl.ini` into `sources/boot.wim` Boot Index 2, and
  authors `win7/boot.iso` + `win7/build.json`.
- `verify_pebridge_qemu.py`: Verifies `boot.iso` under offline QEMU TCG in
  `positive`, `negctrl` (stock non-testsigning BCD -> KMCS 577), and `nocom1`
  (`-serial none`) modes with QMP PNG screenshots and JSON receipts.

The [hardware recipe](../../docs/j516c.md) covers all three editions. The builder accepts `--target vista|win7|win81` and defaults to Windows 7. Choose a new output directory each time. The QEMU verification script's expected serial output and negative control are specific to Windows 7 SP1.
