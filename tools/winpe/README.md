# Glass7 BIOS WinPE Boot Media Tools (`tools/winpe`)

Reusable host-side tools for building small, unattended BIOS-bootable x64 WinPE
ISOs from verified local Windows installation media (Vista SP2, 7 SP1,
and 8.1 Update 3) and verifying them under `qemu-system-x86_64` TCG without
storage or networking.

All verification performed by `verify_winpe_qemu.py` is **host emulation
(QEMU TCG)**. Cross-building `g7peprobe.exe` is a **cross-build**. Neither
replaces **on-device J516c** bring-up runs.

## Contents

- `g7peprobe.c`: Freestanding x64 WinPE guest probe (`subsystem:console:6.0`,
  no CRT, `kernel32.dll` imports only, dynamic `ntdll!RtlGetVersion` to avoid
  Windows 8.1 `GetVersionEx` version spoofing). On verified WinPE, immediately
  emits user-mode `CPUID` leaf `0x4f473750` with subleaf `ECX=dwBuildNumber`
  (fallback marker independent of COM1), binds `ACPI\PNP0501` via
  `drvload.exe %SystemRoot%\inf\msports.inf` (with `wpeinit.exe` + `drvload.exe`
  fallback) if `\\.\COM1` is not prebound, writes sanitized OS version and
  success markers to `\\.\COM1` (16550, 115200 8N1, flow control disabled), and
  displays a persistent visible console banner on screen.
- `build_winpe_iso.py`: Extracts only the required stock BIOS boot files
  (`bootmgr`, `boot/etfsboot.com`, `boot/bcd`, `boot/boot.sdi`, minimal boot
  fonts/resources, and `sources/boot.wim`), explicitly omits `boot/bootfix.bin`,
  updates the WIM bootable index via `wimlib-imagex update` to inject
  `g7peprobe.exe` and `winpeshl.ini`, and authors a compact BIOS El Torito ISO
  via `xorriso -as mkisofs`.
- `verify_winpe_qemu.py`: Boots a generated `boot.iso` under
  `qemu-system-x86_64` TCG (`-machine pc,accel=tcg`, `-nic none`, read-only
  CD-ROM only, no disk storage, `-no-reboot`), validates exact sanitized COM1
  markers, captures a compact PNG screenshot via QMP `screendump`, and writes a
  compact JSON receipt.

## Failure Modes Considered Before Testing

Documented prior to running isolated or end-to-end checks (per workspace
instructions):

1. **Source media drift or accidental mutation**: Wrong/corrupted source ISO or
   modifying reference media. Mitigated by treating reference ISOs read-only and
   verifying SHA-256 against the verified manifest before staging.
2. **`boot/bootfix.bin` prompt stall**: Retaining `bootfix.bin` causes BIOS boot
   to pause on *"Press any key to boot from CD or DVD..."*. Mitigated by
   excluding `bootfix.bin` during extraction and asserting its absence in the
   resulting `boot.iso`.
3. **El Torito load-size mismatch across NT 6.x**: Vista SP2 x64 ships a
   2048-byte `boot/etfsboot.com` (`boot-load-size 4`), whereas Windows 7 SP1
   and 8.1 x64 ship a 4096-byte `boot/etfsboot.com` (`boot-load-size 8`).
   Hardcoding either value breaks the other family. Mitigated by deriving
   `load_size = len(etfsboot.com) // 512` dynamically, rejecting non-512-byte
   multiples, never applying `-boot-info-table`, and verifying the final El
   Torito catalog via `xorriso -report_el_torito plain`.
4. **ISO 9660 naming incompatibilities with `etfsboot.com` / `bootmgr`**:
   Lowercase ISO 9660 root names or trailing `.;1` version suffixes can prevent
   `etfsboot.com` from finding `BOOTMGR` or `bootmgr` from opening `\boot\bcd`.
   Mitigated by authoring uppercase ISO 9660 level 3 with `-d -N` (omit
   trailing periods and version numbers) plus Joliet (`-J -joliet-long`).
5. **Wrong WIM index or lost boot flag**: Stock installation `boot.wim` has two
   images (index 1 = WinPE, index 2 = Setup, marked as `Boot Index: 2`).
   Updating index 1 leaves index 2 launching `setup.exe`. Mitigated by parsing
   `Boot Index` from `wimlib-imagex info`, updating that exact index, and
   asserting `Boot Index` and injected paths afterward.
6. **`winpeshl.ini` launch failure or immediate reboot**: If `winpeshl.ini` is
   malformed, uses the wrong section/path, or the launched process exits
   immediately, `winpeshl.exe` either falls through to `setup.exe` or triggers
   an immediate WinPE reboot before the screen message can be observed.
   Mitigated by writing CRLF ASCII `[LaunchApps]` pointing to
   `%SYSTEMROOT%\System32\g7peprobe.exe` and having `g7peprobe.exe` hold the
   console open (`Sleep`) after completing COM1 and screen output.
7. **Windows 8.1 `GetVersionEx` version lie**: Without an app compatibility
   manifest, `GetVersionEx` reports `6.2.9200` on Windows 8.1 (`6.3.9600`).
   Mitigated by resolving and calling `ntdll!RtlGetVersion` directly.
8. **Missing CRT / DLL dependencies in WinPE**: Standard MinGW executables pull
   in CRT or helper DLLs. Mitigated by compiling `-ffreestanding -nostdlib`
   linking only `-lkernel32` (with dynamic optional lookup of `ntdll`,
   `advapi32`, and `user32`).
9. **COM1 PnP binding (`drvload.exe msports.inf`) or serial flow-control hang**:
   Although `serial.sys` has `Start=1` in WinPE, `ACPI\PNP0501` is not
   pre-enumerated in the offline WinPE registry AND `wpeinit.exe` skips
   `Class=Ports` by default, so `\\.\COM1` returns `ERROR_FILE_NOT_FOUND`
   (`0x2`) even after `wpeinit.exe` completes unless `msports.inf` is loaded
   via `drvload.exe %SystemRoot%\inf\msports.inf`. Mitigated by emitting the
   fixed user-mode `CPUID` leaf `0x4f473750` (`ECX=dwBuildNumber`) first on
   verified WinPE, then running `drvload.exe %SystemRoot%\inf\msports.inf`
   (with a `wpeinit.exe` + `drvload.exe` fallback) while polling `\\.\COM1`,
   explicitly configuring 115200 8N1 with all hardware/software flow control
   disabled, setting explicit write timeouts, and flushing buffers.
10. **Identifier or secret leakage**: WinPE generates `MININT-*` hostnames and
    exposes registry/SMBIOS/path strings. Mitigated by querying only numeric
    kernel version, architecture, and the boolean `MiniNT` key presence, and
    enforcing a strict allowlist check on captured `serial.log` lines.
11. **QEMU TCG CPU / RAM / isolation mismatches**: Windows 8.1 x64 requires
    `cx16` and `lahf_lm` (`0x0000005D` on plain `qemu64`), and RAMDISK
    expansion of Win8.1's `boot.wim` needs ample RAM. Mitigated by booting with
    `-machine pc,accel=tcg -cpu SandyBridge -m 2048 -nic none`, read-only
    CD-ROM only, no disk drives, and `-no-reboot`.
12. **Blank screenshot race**: Capturing `screendump` before the console paints
    produces a blank image. Mitigated by drawing the complete visible banner
    before emitting `[G7PE] screen=ok` and `[G7PE] status=PASS` on COM1, waiting
    2 s after `PASS` is observed, converting PPM to compact PNG, and checking
    that the image is non-uniform.

## Usage

Build one target (e.g. Windows 7 SP1 x64):

```sh
python3 tools/winpe/build_winpe_iso.py \
  --target win7 \
  --media-dir "/path/to/reference/OS Images/windows/Glass7" \
  --out-dir "/path/to/records/pe/win7"
```

Verify the resulting `boot.iso` under QEMU TCG without storage or network:

```sh
python3 tools/winpe/verify_winpe_qemu.py \
  --target win7 \
  --work-dir "/path/to/records/pe/win7"
```

Supported `--target` presets: `vista`, `win7`, `win81`.
