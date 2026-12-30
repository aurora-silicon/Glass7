# Failure Modes: Glass7 Offline NTFS Staging Tool

This document enumerates the failure modes that the offline macOS NTFS staging
tool (`tools/stage`) must detect and fail closed on. It is written prior to
implementation and testing, per repository policy.

Every failure below MUST:
1. Exit with a non-zero status code and a clear diagnostic message on `stderr`.
2. Leave the source `system.raw` image bit-for-bit untouched (never opened for writing).
3. Leave no output file published at `--output` and no stray temporary directories.
4. Never mount any filesystem, invoke `sudo`, or open physical/device nodes.

## 1. Host Path, Permission, and Concurrency Safety

- **FM-PATH-01: Non-regular source file** — `--source` is a directory, symlink,
  block/character device (`/dev/disk*`, `/dev/rdisk*`, `/dev/null`), FIFO, or
  socket. Must open with `O_RDONLY | O_NOFOLLOW | O_NONBLOCK` and require
  `S_ISREG`.
- **FM-PATH-02: Output already exists or is a symlink** — `--output` already
  exists as a file, directory, or symlink (including a dangling symlink). Must
  fail before copying and publish atomically via hard-link (`os.link`) so a
  concurrently created path is never overwritten.
- **FM-PATH-03: Output inside a Git repository** — `--output` (or `--receipt`)
  resolves inside any directory tree containing `.git`. Must refuse to prevent
  committing private disk images or receipts into source control.
- **FM-PATH-04: Insecure output parent directory** — `--output` parent directory
  does not exist, is not a directory, is under `/dev`, or is world-writable
  (`mode & 0o002`). Must refuse.
- **FM-PATH-05: Input/output path aliasing** — `--output` or `--receipt`
  resolves to the same path as `--source`, `--run-cmd`, or inside
  `--drivers-dir`, or `--receipt` aliases `--output`. Must refuse.
- **FM-PATH-06: Source actively locked by a VM or installer** — another process
  (for example QEMU) holds a POSIX write lock (`F_WRLCK`) on `--source`.
  Read-only `fcntl(F_GETLK)` probe must detect and refuse.
- **FM-PATH-07: Source modified concurrently during staging** — `--source`
  changes between pre-copy hash, copy completion, and post-staging check
  (SHA-256 digest, size, inode, or mtime mismatch). Must abort and discard the
  private temporary copy without publishing `--output`.
- **FM-PATH-08: Source writable when read-only required** — when
  `--require-readonly-source` is specified, reject any `--source` with write
  permission bits (`mode & 0o222`) set.
- **FM-PATH-09: Unsafe path characters** — any CLI path contains NUL bytes or
  ASCII control characters. Must refuse.

## 2. MBR Partition Table and Disk Geometry

- **FM-MBR-01: Truncated or oversized/unaligned image** — image smaller than a
  minimal valid MBR + NTFS volume, or not a multiple of 512 bytes.
- **FM-MBR-02: Missing MBR boot signature** — bytes 510..512 of sector 0 are
  not `0x55 0xAA`.
- **FM-MBR-03: GPT protective MBR** — any partition entry has type `0xEE`
  (GPT). This tool targets MBR active NTFS disks only and must refuse GPT.
- **FM-MBR-04: Invalid partition boot flag** — any partition entry has a boot
  indicator other than `0x00` or `0x80`.
- **FM-MBR-05: Zero or multiple active partitions** — fewer than 1 or more than
  1 partition entry has boot indicator `0x80`. Must refuse ambiguity.
- **FM-MBR-06: Active partition is not type `0x07`** — active partition type is
  not `0x07` (HPFS/NTFS/exFAT), e.g., FAT32 (`0x0B`/`0x0C`), extended
  (`0x05`/`0x0F`), or Linux (`0x83`).
- **FM-MBR-07: Out-of-bounds or overlapping partitions** — any non-empty
  partition has `lba_start == 0` (overlaps MBR), `lba_count == 0`,
  `(lba_start + lba_count) * 512 > image_size`, or overlaps another non-empty
  partition.

## 3. NTFS Boot Sector and Clean Powered-Off State

- **FM-NTFS-01: Non-NTFS partition with type `0x07`** — VBR at active
  partition start lacks `0x55 0xAA` signature or OEM ID is not `"NTFS    "`
  (e.g., exFAT `"EXFAT   "`).
- **FM-NTFS-02: Invalid NTFS BPB geometry** — `bytes_per_sector != 512`,
  invalid `sectors_per_cluster` (not power of 2 in 1..128 or cluster > 64 KiB),
  `media_descriptor != 0xF8`, `hidden_sectors != active_lba_start`,
  `total_sectors == 0`, `total_sectors + 1 > active_lba_count`, or `$MFT` /
  `$MFTMirr` cluster outside volume cluster bounds.
- **FM-NTFS-03: Missing or mismatched backup boot sector** — backup VBR at
  `(active_lba_start + total_sectors) * 512` is missing, lacks `0x55 0xAA`,
  lacks `"NTFS    "`, or disagrees with primary BPB core geometry.
- **FM-NTFS-04: Dirty NTFS volume (`VOLUME_IS_DIRTY`)** — `$Volume`
  `$VOLUME_INFORMATION` has the dirty flag (`0x0001`) set, indicating an
  unclean shutdown or pending `chkdsk`. Must refuse (never force-mount).
- **FM-NTFS-05: Unclean NTFS `$LogFile` journal** — `$LogFile` contains
  uncommitted or uncheckpointed transactions (or corrupt restart pages). Must
  refuse without replaying or clearing the journal (`NTFS_MNT_RECOVER` must
  never be used).
- **FM-NTFS-06: Active Windows hibernation / Fast Startup** — `hiberfil.sys`
  contains an active hibernation signature (`hibr` / `HIBR` / `wake` / `WAKE`).
  Must refuse because mutating a hibernated filesystem corrupts Windows on
  resume.
- **FM-NTFS-07: System Reserved active partition footgun** — active NTFS
  partition contains `\Boot\BCD` (case-insensitive) and lacks `\Windows`,
  indicating a Windows System Reserved boot partition rather than `C:\`. Must
  refuse.
- **FM-NTFS-08: Missing `\Windows` when `--require-windows` is set** — active
  partition does not contain a `\Windows` directory (case-insensitive). Must
  refuse.
- **FM-NTFS-09: Unsafe existing target directory** — an existing `\Glass7` (or
  any existing target subdirectory along the staged path, matched
  case-insensitively) is not a directory (e.g. regular file), is an NTFS
  reparse point / junction / symlink (`FILE_ATTR_REPARSE_POINT`), or is
  EFS-encrypted (`FILE_ATTR_ENCRYPTED`). Must refuse. (An existing regular,
  non-reparse, non-encrypted `C:\Glass7` directory — for example containing
  pre-existing `AUTORUN.CMD` created before poweroff — MUST be supported and
  reused safely.)
- **FM-NTFS-10: Target file collision (no overwrite)** — `C:\Glass7\RUN.CMD` or
  any target driver file (matched case-insensitively) already exists on the
  NTFS volume as a file or directory. Must refuse before copying or mutating
  the image; never overwrite existing files.
- **FM-NTFS-11: Pre-existing guest files disturbed** — any pre-existing file or
  entry inside a reused `C:\Glass7` (such as `AUTORUN.CMD`) is modified,
  truncated, or removed during staging. Must snapshot pre-existing entries in
  reused directories before injection and verify them bit-for-bit preserved
  on read-only readback.
- **FM-NTFS-12: Insufficient NTFS free space** — free clusters on the volume
  cannot accommodate the staged files plus metadata overhead (MFT records,
  directory index allocations, safety reserve). Must refuse before modifying
  the volume.

## 4. Payload Validation (`RUN.CMD` and Driver Folder)

- **FM-PAY-01: Invalid `RUN.CMD`** — `--run-cmd` is missing, a symlink, not a
  regular file, empty (0 bytes), larger than the safety cap (1 MiB), or
  contains NUL (`0x00`) bytes.
- **FM-PAY-02: Invalid `--drivers-dir`** — missing, a symlink, not a directory,
  or contains zero regular files.
- **FM-PAY-03: Symlink or special file inside `--drivers-dir`** — any nested
  entry is a symlink, FIFO, socket, or device node (prevents host filesystem
  escape and TOCTOU traversal).
- **FM-PAY-04: Host metadata / VCS leakage** — any file or directory inside
  `--drivers-dir` is `.DS_Store`, `._*`, `.git`, `.Spotlight-V100`,
  `.Trashes`, or `.fseventsd`. Must fail closed instead of silently injecting
  host metadata into the Windows guest.
- **FM-PAY-05: Unsafe Windows/NTFS filename or path** — any relative path
  component in `--drivers-dir` or `--drivers-subdir`:
  - is empty, `.`, or `..`;
  - contains NTFS/Win32 forbidden characters (`< > : " / \ | ? *`) or control
    chars (`0x00..0x1F`, `0x7F`);
  - starts or ends with whitespace or ends with `.`;
  - matches a Windows reserved device name (`CON`, `PRN`, `AUX`, `NUL`,
    `COM1`..`COM9`, `LPT1`..`LPT9`, with or without extension);
  - exceeds 255 UTF-16 code units, or produces a guest path exceeding 240
    characters (Win32 `MAX_PATH` safety margin).
- **FM-PAY-06: Case-insensitive path collision** — two entries in the same
  directory differ only by ASCII/Unicode case (e.g., `Drv.sys` and `drv.sys`),
  or `--drivers-subdir` collides case-insensitively with `RUN.CMD`.
- **FM-PAY-07: Payload limits exceeded** — total driver file count or total
  byte size exceeds configured safety bounds, or `--drivers-dir` files change
  between manifest scan and NTFS write (verified by exact size + SHA-256).

## 5. Injection Integrity, Isolation, and Privacy

- **FM-INT-01: Out-of-partition write** — backend attempts to write outside
  `[active_part_offset, active_part_offset + active_part_length)`. Must be
  blocked at the C slice I/O layer AND verified post-staging by comparing
  SHA-256 hashes of all bytes before and after the active partition against
  the source image.
- **FM-INT-02: Truncated or corrupted NTFS write** — read-back from a fresh
  read-only NTFS open fails to match the exact byte length and SHA-256 of
  `C:\Glass7\RUN.CMD` and every injected driver file, or fails clean unmount /
  clean read-only re-open.
- **FM-INT-03: Directory index corruption under scale** — injecting enough
  files into a single directory to trigger NTFS B+ tree `INDEX_ROOT` ->
  `INDEX_ALLOCATION` node splits must remain readable and consistent across
  independent NTFS parsers (`libntfs-3g`, `ntfsprogs`, and `7z`).
- **FM-PRIV-01: Private host data leakage** — JSON receipts, CLI output, and
  checked-in files under `tools/stage/` must not embed local usernames,
  hostnames, absolute host filesystem paths, machine serials, or Windows keys.
