# Glass7 Offline NTFS Staging Tool (`tools/stage`)

Host-side macOS tool for safely injecting `C:\Glass7\RUN.CMD` and a folder of
driver files into a **fresh private copy** of a powered-off MBR active NTFS
`system.raw` disk image.

- **Pure userspace**: uses Tuxera `libntfs-3g` through a bounds-clamped
  partition-slice C helper (`g7ntfs`). Never mounts any filesystem, never uses
  FUSE, never runs `sudo`, and never touches physical disks or `/dev/*`.
- **Preserves original**: opens `--source` strictly read-only (`O_NOFOLLOW`),
  probes POSIX write locks (`F_GETLK`), copies into a private temporary file,
  verifies the original's metadata and SHA-256 before and after staging, and
  publishes `--output` atomically with `os.link` (never overwriting an existing
  path).
- **Supports existing `C:\Glass7`**: if the Windows bring-up image already has
  a regular `C:\Glass7` directory (for example containing `AUTORUN.CMD` and no
  `RUN.CMD`), reuses that directory safely without overwriting any existing
  files and verifies pre-existing entries remain bit-for-bit intact.
- **Fail-closed**: rejects unsafe paths, outputs inside Git repositories,
  world-writable output directories, symlinks, active/dirty/hibernated NTFS
  volumes, System Reserved partitions, NTFS reparse points / EFS-encrypted
  target directories, file overwrite collisions, host metadata leakage
  (`.DS_Store`, `._*`, `.git`), invalid Win32/NTFS filenames, and out-of-slice
  modifications.
- **No private data in outputs**: JSON receipts and checked-in tool files omit
  local host paths, usernames, hostnames, machine identifiers, and pre-existing
  guest filenames.

See [FAILURE_MODES.md](FAILURE_MODES.md) for the complete catalog of documented
failure modes (`FM-*`).

## Files

- `stage.py` — main Python 3 CLI (stdlib only; orchestrates validation,
  private copying, `g7ntfs` invocation, verification, and receipt emission).
- `g7ntfs.c` — C11 pure-userspace NTFS partition-slice backend linked against
  `libntfs-3g` (`inspect`, `preflight`, `inject`, `verify`).
- `build_backend.sh` — builds `g7ntfs` (and optionally pinned Tuxera
  `ntfs-3g` `2022.10.3`, pure userspace without FUSE) into a private directory
  outside Git.
- `FAILURE_MODES.md` — failure-mode catalog written before implementation and
  testing.
- `test_e2e.py` — end-to-end integration test suite using synthetic throwaway
  MBR+NTFS disk images, independent cross-verification (`g7ntfs`, `ntfsprogs`,
  and `7z`), and negative fail-closed coverage.

## Build the Userspace Backend

Generated binaries and third-party build trees must stay outside Git. Build
into a private directory (for example, `0700` outside the repository):

```sh
# If libntfs-3g is NOT already installed on the host, fetch and build pinned
# Tuxera ntfs-3g 2022.10.3 (pure userspace, no FUSE, no sudo) into a private prefix:
./build_backend.sh \
  --ntfs3g-prefix /path/to/private/ntfs3g-prefix \
  --build-ntfs3g \
  --out /path/to/private/bin/g7ntfs

# If libntfs-3g is already available in a prefix or via pkg-config:
./build_backend.sh \
  --ntfs3g-prefix /path/to/private/ntfs3g-prefix \
  --out /path/to/private/bin/g7ntfs
```

`build_backend.sh` refuses output paths or prefixes located inside any Git
working tree.

## CLI Usage

### Stage a fresh private copy

```sh
python3 stage.py \
  --backend /path/to/private/bin/g7ntfs \
  --source /path/to/private/system.raw \
  --output /path/to/private/staged-system.raw \
  --run-cmd /path/to/RUN.CMD \
  --drivers-dir /path/to/driver-folder \
  --receipt /path/to/private/receipt.json
```

This creates a fresh private copy at `--output` containing:
- `C:\Glass7\RUN.CMD` (exact bytes of `--run-cmd`)
- `C:\Glass7\drivers\...` (recursive contents of `--drivers-dir`; customize
  the subfolder under `C:\Glass7` with `--drivers-subdir`)

If `C:\Glass7` (or a target subdirectory) already exists on the source image as
a regular, non-reparse, non-encrypted NTFS directory (for example created by
Windows bring-up scripts with `AUTORUN.CMD` present and `RUN.CMD` absent), new
files and subdirectories are added into it while preserving all existing files.
Existing files are **never** overwritten.

### Read-only preflight inspection (no copy, no writes)

```sh
python3 stage.py \
  --backend /path/to/private/bin/g7ntfs \
  --source /path/to/private/system.raw \
  --inspect-only
```

### Options

| Flag | Default | Description |
| --- | --- | --- |
| `--source PATH` | required | Powered-off MBR active NTFS `system.raw` (never modified). |
| `--output PATH` | required* | New private output file path outside Git (*not needed with `--inspect-only`). |
| `--run-cmd PATH` | required* | Host batch file injected as `C:\Glass7\RUN.CMD` (1 B..1 MiB, no NUL bytes). |
| `--drivers-dir PATH` | required* | Host directory of driver files injected under `C:\Glass7\<drivers-subdir>`. |
| `--drivers-subdir NAME` | `drivers` | Relative subfolder under `C:\Glass7` (cannot collide with `RUN.CMD`). |
| `--receipt PATH` | none | Write sanitized JSON receipt to a new private file outside Git. |
| `--backend PATH` | `$G7NTFS_BIN` / `PATH` | Path to compiled `g7ntfs` executable. |
| `--require-windows` | off | Require a `\Windows` directory on the active NTFS partition. |
| `--require-readonly-source` | off | Fail closed if `--source` has write bits (`0222`) set. |
| `--writable-output` | off | Publish `--output` with mode `0600` instead of default read-only `0400`. |
| `--max-driver-files N` | `2048` | Safety cap on total regular files in `--drivers-dir`. |
| `--max-driver-bytes N` | `268435456` | Safety cap on total driver payload bytes (256 MiB). |
| `--inspect-only` | off | Validate MBR, NTFS VBR, and clean NTFS state without copying or writing. |

### Exit Codes

- `0`: Validation/staging completed and all read-back and preservation checks passed.
- `1`: Fail-closed validation, safety, NTFS, or verification error (diagnostic on `stderr`; source untouched; no output published).
- `2`: CLI argument usage error.

### Receipt Format (`glass7.stage.receipt.v1`)

`stage.py` prints a sanitized JSON receipt to `stdout` (and optionally writes
it to `--receipt`). It contains only bounded, non-private metadata:
- `image_bytes`, `source_sha256`, `output_sha256`, `output_mode`
- `active_partition` geometry (`index`, `type`, `lba_start`, `lba_count`, `offset_bytes`, `length_bytes`)
- `ntfs` metadata (`major`, `minor`, `cluster_size`, `has_windows`, `clean`)
- `checks` (`original_preserved`, `outside_partition_preserved`, `readback_verified`, `dirs_created`, `dirs_reused`, `preexisting_entries_preserved`, `files_written`, `bytes_written`)
- `staged_dirs` and `staged_files` (guest `C:\Glass7\...` paths with exact byte sizes and SHA-256 digests)

## End-to-End Integration Testing

Run the throwaway-image integration suite in a private directory outside Git:

```sh
python3 test_e2e.py \
  --work-dir /path/to/private/stage-test \
  --backend /path/to/private/stage-test/bin/g7ntfs \
  --ntfs3g-prefix /path/to/private/stage-test/ntfs3g-prefix \
  --artifact /path/to/private/stage-test/e2e-artifact.json
```

The suite synthesizes throwaway MBR+NTFS disk images using `mkntfs` (pure
userspace, no mount, no sudo), exercises both fresh volumes and pre-existing
`C:\Glass7` (with `AUTORUN.CMD` and existing subdirs), verifies staged results
independently via `g7ntfs`, `ntfsprogs` (`ntfsinfo`, `ntfsls`, `ntfscat`,
`ntfsfix -n`), and `7z`, verifies all documented fail-closed scenarios, and
writes a sanitized, repeatable E2E artifact JSON.
