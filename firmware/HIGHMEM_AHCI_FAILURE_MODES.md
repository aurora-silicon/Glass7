# Glass7 HighMem (>2 GiB Guest RAM) & Fast AHCI Storage — Failure Modes

Written before implementation per workspace testing discipline (`AGENTS.md`). Every failure mode (`FM-HM-*`, `FM-AHCI-*`, `FM-REG-*`) documented below is defended in `highmem-4g.patch`, `ahci-fast-io.patch`, and `tools/stage/enable_msahci.py`, and verified end-to-end by `verify_highmem_ahci.py`.

---

## Part 1 — HighMem (>2 GiB Guest RAM: 4 GiB / 8 GiB / 16 GiB)

### 1.1 GPA Truncation, Arithmetic Wraparound & Split Low/High Address Space

1. **`FM-HM-01`: 32-bit GPA truncation or missing High-RAM split (`uint32_t` casts / >3 GiB RAM)**
   - *Failure*: Any `CSM_U32`/`UINT32` truncation of guest physical addresses above `0xFFFFFFFF` aliases High RAM (`>= 0x1_0000_0000`) onto Low RAM or the PCI MMIO hole (`0xC0000000..0xFFFFFFFF`). Similarly, treating `M->Ram` as linearly indexed by `GPA` for `RamSize > 3 GiB` maps `[0xC0000000..0xFFFFFFFF]` over guest RAM and loses the upper `1 GiB` of a 4 GiB allocation.
   - *Mitigation*: Partition RAM cleanly around `CSM_GPA_PCI_HOLE_BASE = 0xC0000000ULL` (`LowRamSize = min(RamSize, 3 GiB)`, `HighRamSize = max(0, RamSize - 3 GiB)`). Route all host-pointer translations through a single 64-bit, overflow-safe `CsmGpaToHva(M, Gpa, Len)` helper that maps:
     - `[0x00000 .. 0xA0000)` -> `M->Ram + Gpa`
     - `[0xC8000 .. 0xF0000)` -> `M->Ram + Gpa`
     - `[0x100000 .. LowRamSize)` -> `M->Ram + Gpa`
     - `[0x1_0000_0000 .. 0x1_0000_0000 + HighRamSize)` -> `M->Ram + LowRamSize + (Gpa - 0x1_0000_0000)`
     and returns `NULL` for VGA VRAM (`0xA0000..0xBFFFF`), VGA/BIOS ROM (`0xC0000..0xC7FFF`, `0xF0000..0xFFFFF`), the PCI MMIO hole (`0xC0000000..0xFFFFFFFF`), any range crossing a boundary, and any out-of-bounds GPA.

2. **`FM-HM-02`: 64-bit addition wraparound in GPA bounds checks (`AuroraCsmMmu.c`, `AuroraCsmCpu.c`, `AuroraCsmHwMmu.c`)**
   - *Failure*: Existing checks written as `PhysAddr + Size <= M->LowRamSize` (in `CsmPhysRamEntryPtr` in `AuroraCsmMmu.c`, `AtomicResolveRam` in `AuroraCsmCpu.c`, and 2 MiB block validation in `AuroraCsmHwMmu.c`) wrap `uint64_t` to `0` when `PhysAddr >= 0xFFFFFFFFFFFFFFF0ULL`, passing `<= M->LowRamSize` and `>= CSM_GPA_EXT_RAM_BASE` and dereferencing `M->Ram + PhysAddr` out-of-bounds. Similarly, `CsmSmcNotifyWrite` loops infinitely if `PhysAddr + Len - 1` overflows `uint64_t`.
   - *Mitigation*: Rewrite all bounds checks as subtraction-based non-overflowing checks (`Gpa < Limit && Len <= (Limit - Gpa)` via `CsmGpaToHva`), clamp `EndPage` on overflow in `CsmSmcNotifyWrite`, and use `CsmGpaToHva` in `CsmPhysRead8..64` / `CsmPhysWrite8..64` so both Low RAM and High RAM share the O(1) fast path safely.

3. **`FM-HM-03`: Unaligned `RamSize` breaking 2 MiB superpage alignment or `CodePageCount` indexing**
   - *Failure*: If `RamSize` is not 4 KiB-aligned (or `LowRamSize` is not 2 MiB-aligned when `HighRamSize > 0`), `CsmPhysToCodeBit` / `HasCodeIn2M` misaligns 2 MiB code-page checks (`(Bit0 & 511) != 0`), and ARM64 2 MiB L2 block descriptors for High RAM lose 2 MiB alignment.
   - *Mitigation*: Enforce 4 KiB-aligned `RamSize` (`RamSize &= ~0xFFFULL`) in `CsmMachineInit`, keep `CSM_GPA_PCI_HOLE_BASE = 0xC0000000ULL` (exact 2 MiB multiple), allocate `M->Ram` 2 MiB-aligned in `AuroraCsmUefiHost.c`, and assert `LowRamSize <= CSM_GPA_PCI_HOLE_BASE` and `FwReserveBase + CSM_FW_RESERVE_SIZE <= LowRamSize`.

4. **`FM-HM-04`: `CsmPhysRead8/16/32/64` & `CsmPhysWrite8/16/32/64` silently dropping High-RAM fast path or straddling boundary**
   - *Failure*: Existing `CsmPhysRead8..64` / `CsmPhysWrite8..64` fast paths only checked `PhysAddr < M->LowRamSize`, pushing every High-RAM (`>= 4 GiB`) access onto the slow multi-branch loop; naive High-RAM fast paths could also miss straddling `LowRamSize` or `HighRamEnd`.
   - *Mitigation*: Dispatch via `CsmGpaToHva(M, PhysAddr, N)`, which handles both `[0x100000, LowRamSize)` and `[0x1_0000_0000, 0x1_0000_0000 + HighRamSize)` in O(1) while falling back cleanly to `CsmPhysRead`/`CsmPhysWrite` for boundary-crossing, ROM, VGA, or MMIO accesses.

### 1.2 E820 Memory Map, CMOS, SMBIOS & ACPI Consistency

5. **`FM-HM-05`: E820 usable RAM overlapping 32-bit PCI MMIO hole (`0xC0000000..0xFFFFFFFF`) or system MMIO**
   - *Failure*: Any E820 entry of Type 1 (Usable RAM) intersecting `[0xC0000000..0xFFFFFFFF]` causes Windows `ntoskrnl.exe` / `pci.sys` to allocate kernel pages on top of VGA BAR0 (`0xE0000000`), VGA BAR2 (`0xFEBC0000`), AHCI ABAR (`0xFEBF0000`), HDA (`0xFEBA0000`), xHCI (`0xFEBA4000`), IOAPIC (`0xFEC00000`), HPET (`0xFED00000`), or LAPIC (`0xFEE00000`) -> immediate bugcheck / silent MMIO corruption.
   - *Mitigation*: `BiosBuildE820Map` strictly caps low usable RAM at `FwBase <= LowRamSize - 4 MiB` (`0xBFC00000` for `>= 3 GiB`), places ACPI Reclaim (`0xBFC00000..0xBFC40000`), ACPI NVS (`0xBFC40000..0xBFC80000`), and UEFI RT Reserved (`0xBFC80000..0xC0000000`) below `0xC0000000`, leaves `[0xC0000000..0xFEC00000)` unallocated for PCI root bridge BARs, marks `[0xFEC00000..0x1_0000_0000)` Type 2 Reserved, and places High RAM strictly at `[0x1_0000_0000 .. 0x1_0000_0000 + HighRamSize)` (Type 1). Export `CsmBiosGetE820Entry` so tests and diagnostics verify the exact E820 table invariants (strict monotonicity, zero overlaps, zero PCI-hole intersection, exact usable byte sum).

6. **`FM-HM-06`: SMBIOS Type 19 claiming contiguous RAM across the PCI MMIO hole**
   - *Failure*: Baseline `AuroraCsmAcpi.c` emits a single SMBIOS Type 19 (`Memory Array Mapped Address`) entry spanning `[0 .. RamKb - 1]`, which for 4/8/16 GiB RAM falsely claims `[0xC0000000 .. 0xFFFFFFFF]` is mapped DRAM and truncates the top 1 GiB of High RAM.
   - *Mitigation*: Emit two SMBIOS Type 19 entries when `HighRamSize > 0`: `[0 .. LowRamSize - 1]` and `[0x1_0000_0000 .. 0x1_0000_0000 + HighRamSize - 1]`, using extended 64-bit byte bounds automatically if KiB bounds ever exceed 32 bits.

7. **`FM-HM-07`: Missing ACPI SRAT & 64-bit PCI `_CRS` window (`QWordMemory`) / malformed AML PkgLength**
   - *Failure A*: Without ACPI `SRAT` documenting split Low+High RAM memory affinities and LAPIC affinities, NUMA/memory-topology queries in Windows and diagnostics lack formal ACPI high-memory declarations.
   - *Failure B*: Without a 64-bit `QWordMemory` window in `PCI0._CRS` strictly above `HighRamEnd`, `pci.sys` has no 64-bit MMIO window for 64-bit BARs; conversely, an incorrectly patched AML `PkgLength` or buffer length causes `acpi.sys` `BSOD 0xA5 (ACPI_BIOS_ERROR)`.
   - *Mitigation*:
     - Emit ACPI `SRAT` (Rev 2) with Type 0 LAPIC entries (`0..NumVcpus-1`) and Type 1 Memory Affinity entries for Low RAM `[0 .. LowRamSize)` and High RAM `[0x1_0000_0000 .. 0x1_0000_0000 + HighRamSize)`, linked in both `RSDT` and `XSDT`.
     - When `HighRamSize > 0`, splice a 46-byte `QWordMemory` descriptor (`[AlignUp4G(HighRamEnd) .. +16 GiB)`) immediately before the `0x79 0x00` EndTag of `PCI0._CRS` in the runtime DSDT copy, update `_CRS` Buffer size, `_CRS` Buffer `PkgLength`, `PCI0` Device `PkgLength`, `_SB_` Scope `PkgLength`, DSDT Header `Length`, and DSDT checksum, and verify the emitted DSDT binary with `iasl -d` in E2E testing.

8. **`FM-HM-08`: CMOS >4 GiB memory registers (`0x5B..0x5D`) or `INT 15h E801h/88h` overflow**
   - *Failure*: Overflowing 16-bit CMOS `0x34/0x35` (`Above16M64K`) or `INT 15h AX=E801h` (above-16M 64 KiB count) if `HighRamSize` is accidentally folded into Low RAM, or failing to populate 24-bit CMOS `0x5B..0x5D` (`HighRamSize / 65536`).
   - *Mitigation*: Keep `0x34/0x35` and `E801h` strictly bounded to `LowRamSize` (`<= 3072 MiB`, max `0xBF00 < 0xFFFF`), and keep `0x5B..0x5D` storing `M->HighRamSize / 65536ULL` (supports up to 1 TiB above 4 GiB).

### 1.3 UEFI Host Allocation, Scratch Sizing, Hardware MMU & JIT

9. **`FM-HM-09`: Hardcoded 2048 MiB ceiling, 4096 MiB config cap, and `ScratchBuf` exhaustion**
   - *Failure A*: `AuroraCsmUefiHost.c` hardcodes `ReqRamMiB = 2048u` (overriding config), `LoadCsmSettings` caps `Cfg.CsmRamMiB <= 4096u`, and `TryMiB` only tries `{Req, 1536}` — blocking 4 GiB / 8 GiB / 16 GiB boots.
   - *Failure B*: `CodePageBmp` grows with `RamSize / 32768` (`128 KiB` @ 4 GiB, `256 KiB` @ 8 GiB, `512 KiB` @ 16 GiB). Combined with a 512 KiB AHCI bounce buffer, fixed `ScratchBytes` risks crowding out `Vga.RenderBuf` or failing `CsmMachineInit`.
   - *Mitigation*: Introduce configurable `G7_GUEST_RAM_MIB` (default `4096u`, accepting `4096` / `8192` / `16384` MiB via compile-time macro or AuroraBios config up to `16384u`), build a strictly non-increasing descending fallback ladder (`Req -> 8192 -> 4096 -> 2048 -> 1536`, never allocating more than requested), scale `ScratchBytes` by `((UINTN)ReqRamMiB * 32u)` + 1 MiB storage headroom, and saturate `Info.RamKiB` safely.

10. **`FM-HM-10`: EL1 HW-MMU shadow page table pool exhaustion (`TTBR1_EL1` L1/L2/L3) & partial identity-map check**
    - *Failure A*: Baseline `HWMMU_GLOBAL_POOL_PAGES = 1024` (4 MiB) holds at most ~1000 L3 tables (~2.0 GiB of 4 KiB pages). Under 4–16 GiB Windows working sets (PFN DB + file cache + kernel pools), `GlobalPool` and `LocalPool` exhaust rapidly, forcing frequent `HwMmuResetAll()` + `TLBI VMALLE1` storms.
    - *Failure B*: `VerifyIdentityMap1to1(M->Ram)` only probes offset 0 of `M->Ram`, missing any non-1:1 tail mapping across a 4–16 GiB host allocation.
    - *Failure C*: `HwMmuDemandFill` drops PSE-36 high bits (`((Pde >> 13) & 0xFF) << 32`) in 32-bit legacy PSE mode, aliasing >4 GiB PSE-36 frames to low RAM.
    - *Mitigation*: Double `HWMMU_GLOBAL_POOL_PAGES` (`1024 -> 2048`, 8 MiB) and `HWMMU_LOCAL_POOL_PAGES` (`1024 -> 2048`, 8 MiB) and `HWMMU_NONGLOBAL_KERN_MAX` (`4096 -> 8192`), probe `VerifyIdentityMap1to1` at `M->Ram`, `M->Ram + M->LowRamSize` (when `HighRamSize > 0`), and `M->Ram + M->RamSize - 4096ULL`, and restore PSE-36 high physical bits in `HwMmuDemandFill`.

11. **`FM-HM-11`: JIT SMC tracking & fast-path GPA bounds across >4 GiB RAM**
    - *Failure*: If `JitPhysToCodeBit` / `CsmPhysToCodeBit` disagrees with `M->CodePageCount` for GPAs `>= 0x1_0000_0000`, or if `SmcCodeMarkRing` truncates PFNs or Bloom filters miss high-RAM writes, self-modifying code in High RAM executes stale native translations.
    - *Mitigation*: Audited `AuroraCsmJitA64.c` & `AuroraCsmHwMmu.c`:
      - `CsmPhysToCodeBit` and `JitPhysToCodeBit` identically map High RAM to packed bitmap indices `(LowRamSize + (Gpa - 0x1_0000_0000)) >> 12` (`< CodePageCount = RamSize >> 12`), covering up to 16+ GiB continuously.
      - `SmcCodeMarkRing` encodes 32-bit PFN `(CSM_U32)(PageBase >> 12)` (supports up to 16 TiB GPA without truncation).
      - `MarkBloom`/`TestBloom` hash `(PhysPage >> 12) & 0x3FFFFu` identically on producer and consumer (sound: zero false negatives; modulo collisions only cause conservative extra flushes).
      - JIT `EmitTlbLookupReg` operates on 48-bit canonical linear VAs and 64-bit `HostAddend`, unaffected by GPA width.

12. **`FM-HM-12`: GPU Arena (`G7Accel2d.inc`) & `G7W11` WDDM KMD BAR2 64-bit GPA compatibility**
    - *Audit Result (verified read-only; outside patch file ownership)*:
      - `G7Accel2d.inc` (`G7Accel2dRamPage`) and `G7Accel2dService.inc` (`G7Accel2dSrvRamPage`) enforce `PhysPage < FwReserveBase` ONLY when `PhysPage < CSM_GPA_PCI_HOLE_BASE`, and delegate High RAM (`>= 0x1_0000_0000`) directly to `CsmPhysGetRamPagePtr(M, PhysPage)` -> works cleanly for 4/8/16 GiB!
      - `G7_2D_REG_DESC_LO`/`HI` assemble full 64-bit `DescGpa`. `G7Accel2dGuestCopy` shifts `uint32_t Pfn` as `(CSM_U64)Pfns[Idx] << 12` (44-bit GPA = 16 TiB reach!).
      - `G7W11` `miniport.c:373` allocates the 64 KiB descriptor with `high.QuadPart = 0xFFFFFFFFULL` (safely satisfied from `3072 MiB` Low RAM), and `memory.inc:281` stores full 32-bit PFNs (`<= 0xFFFFFFFF`) for aperture MDLs -> High-RAM WDDM aperture surfaces work natively with zero 32-bit truncation!

---

## Part 2 — Fast AHCI Storage (`8086:2922`, `msahci.sys`) & `--ahci-only`

13. **`FM-AHCI-01`: `STOP 0x0000007B (INACCESSIBLE_BOOT_DEVICE)` on Windows 7 boot after switching IDE -> AHCI**
    - *Failure*: Windows 7 installed on PIIX3 IDE leaves `HKLM\SYSTEM\CurrentControlSet\Services\msahci\Start = 3` (SERVICE_DEMAND_START). When the boot disk moves exclusively to ICH9 AHCI (`00:1F.2`, `PCI\VEN_8086&DEV_2922&CC_0106`), `winload.exe` does not preload `msahci.sys`, so the kernel cannot mount `\Device\HarddiskVolume1` and crashes with `STOP 0x7B`.
    - *Mitigation*: `tools/stage/enable_msahci.py` edits the offline `SYSTEM` registry hive (`ControlSet00N\Services\msahci\Start = 0`, plus `storahci` / `StartOverride` support for Win8.1+) BEFORE booting on `--ahci-only`, with backup, clean-hive checks, checksum recomputation, and read-back verification.

14. **`FM-AHCI-02`: Duplicate disk signature / dual-path corruption when both PIIX3 IDE and ICH9 AHCI expose `CSM_DRIVE_HDD`**
    - *Failure*: In baseline AuroraCsm, both PIIX3 IDE Channel 0 and ICH9 AHCI Port 1 back onto `CSM_DRIVE_HDD`. Windows 7 enumerates both `pciide.sys` and `msahci.sys`, sees two disks with identical MBR disk signatures, marks one offline or corrupts NTFS metadata through incoherent host OS page caches.
    - *Mitigation*: `ahci-fast-io.patch` adds `CSM_HOST_OPS.AhciOnly` (`--ahci-only` topology, default enabled in `AuroraCsmUefiHost.c` when patch is applied):
      - Exposes `CSM_DRIVE_HDD` **strictly on ICH9 AHCI Port 0** (`PI = 0x01`, `CAP.NP = 0`, PCI `0x92 = 0x01`).
      - Hides PIIX3 IDE Channel 0 HDD completely (`IdeChannelHasDrive(M, 0) == FALSE`, floating bus `0xFF`, PIIX3 `IDETIM` primary decode `Cfg[0x41] = 0x00`), while preserving Secondary IDE ATAPI CD-ROM if `CdSize > 0` (and NOT duplicating CD-ROM on AHCI Port 1).
      - BIOS `INT 13h` (`DL=0x80`) still reads `CSM_DRIVE_HDD` directly via `Host.ReadDisk`, so legacy boot (`bootmgr` -> `winload.exe` -> `msahci.sys`) transitions seamlessly.

15. **`FM-AHCI-03`: 64-bit `DBAU`/`CTBAU`/`CLBU`/`FBU` addressing bugs for >4 GiB High-RAM DMA buffers**
    - *Failure*: Truncating upper 32 bits of `CLB`/`CLBU`, `FB`/`FBU`, `CTBA`/`CTBAU`, or PRDT `DBA`/`DBAU`, or failing to advertise `CAP.S64A` (bit 31), corrupts Low RAM or causes `msahci.sys` to bounce every >4 GiB transfer through slow double-buffered low-RAM bounce pages.
    - *Mitigation*: Keep `CAP.S64A = 1`, assemble full 64-bit GPAs for `CLB|CLBU`, `FB|FBU`, `CTBA|CTBAU`, and every PRDT `DBA|DBAU` (`Dba & ~1ULL` per AHCI 1.3 §4.2.3.3), and resolve directly through 64-bit `AhciGpaToRamPtr` (matching `CsmGpaToHva` for both `< 3 GiB` and `>= 4 GiB` RAM).

16. **`FM-AHCI-04`: DMA into PCI MMIO hole (`0xC0000000..0xFFFFFFFF`), ROM/VGA holes, or OOB GPAs silently succeeding or recursing**
    - *Failure*: Baseline `AuroraCsmStorage.c` passes guest-supplied `CLB`, `FB`, `CTBA`, and PRDT `DBA` directly to `CsmPhysRead`/`CsmPhysWrite`, which silently returns `0xFF`/discards writes and returns `CSM_TRUE` for unmapped MMIO — or worse, recurses into `CsmAhciRead`/`CsmAhciWrite` if `DBA` targets `0xFEBF0000` (AHCI ABAR) while `CsmDevLock` is held!
    - *Mitigation*: Pre-validate `HdrAddr` (32 B), `Ctba` (`0x80 + Prdtl * 16` B), `FbBase` (256 B when `FRE=1`), and EVERY PRDT entry (`[Dba, Dba + EntLen)`) against `AhciGpaToRamPtr` BEFORE executing any disk read/write. Reject any MMIO-hole, ROM/VGA, misaligned (`Dba & 1`), wrapping, or OOB GPA with `PxIS |= HBDS (1<<28) | TFES (1<<30)`, `Status = 0x51`, `Error = 0x04`, `PRDBC = 0`, and zero disk/MMIO mutation.

17. **`FM-AHCI-05`: PRDT scatter/gather split across 4 KiB page boundaries & insufficient PRDT capacity**
    - *Failure A*: Windows StorPort/msahci routinely submits 64–512 KiB transfers split across 16–128 non-contiguous 4 KiB (or sub-page offset!) PRDT entries spanning both Low RAM and High RAM. A PRDT entry starting at `0xBFFFF800` with `DBC = 4095` (4096 B) straddles `0xC0000000` (PCI MMIO hole); a naive start-address check misses the second half!
    - *Failure B*: A malformed command whose PRDT total byte sum is smaller than `Count * 512` would write partial sectors to disk before discovering the short PRDT.
    - *Mitigation*: Pre-scan and validate EVERY PRDT entry's full span `[Dba, Dba + EntLen)` (rejecting boundary straddlers and summing total capacity up to `TotalBytes`) BEFORE performing disk I/O, and coalesce arbitrary 4 KiB/unaligned PRDT fragments into contiguous 64 KiB–512 KiB disk I/O bursts in `M->Ahci.XferTmp` (512 KiB).

18. **`FM-AHCI-06`: NVMe COW 64 KiB line flush amplification & ordering hazards on unaligned multi-PRDT writes**
    - *Failure*: `Glass7Disk.inc` + `hv_g7_cow.inc` commit one 64 KiB COW line (`nvme_write_blocks` + `nvme_flush` + COW map update + `nvme_flush`) per `StorageWriteDisk` touch. If a large AHCI write starts at a non-64 KiB-aligned disk offset (e.g. LBA 63 = byte `32256`) and streams in fixed-size chunks whose boundaries don't align to 64 KiB, the chunk-boundary 64 KiB COW line gets committed TWICE (double NVMe flush latency!). Additionally, partial writes on a failing PRDT leave torn disk state.
    - *Mitigation*:
      - Increase `M->Ahci.XferTmpSize` / `CSM_AHCI_TMP_FALLBACK_SIZE` from 256 KiB to **512 KiB** (coalescing up to 8 full 64 KiB COW lines per `StorageWriteDisk` call).
      - When a write exceeds 512 KiB, size the first chunk to end on an exact 64 KiB disk offset (`TmpSize - (Off & 65535u)`), so every subsequent 512 KiB chunk starts AND ends on a 64 KiB COW line boundary (zero double-committed boundary lines).
      - Pre-validate the entire PRDT chain and LBA range BEFORE calling `StorageWriteDisk` so invalid commands never write partial COW lines.

19. **`FM-AHCI-07`: Out-of-bounds LBA silently returning zero-filled read success**
    - *Failure*: Baseline `AuroraCsmStorage.c` omits LBA range checking on AHCI READ/WRITE commands; `StorageReadDiskPadded` returns `CSM_TRUE` + zero buffer when `ByteOffset >= DiskSize`, hiding OOB LBA errors from the guest OS!
    - *Mitigation*: Validate `TotalSectors = DiskSize / 512ULL` and reject `Lba >= TotalSectors || (CSM_U64)Count > TotalSectors - Lba` on all AHCI ATA READ/WRITE (28-bit, 48-bit, and FPDMA `0x60`/`0x61`) with `Status = 0x51`, `Error = 0x10` (IDNF), `PxIS |= TFES (1<<30)`, `PRDBC = 0`.

20. **`FM-AHCI-08`: Missing `PxIS.TFES`/`HBDS`, stuck `PxSACT`, `PendingDeadlineNs` starvation, and redundant IRQ storms**
    - *Failure A*: Baseline `AhciExecSlot` never sets `PxIS.TFES` (bit 30) on ATA errors, causing `msahci.sys` error handling to misclassify failed transfers.
    - *Failure B*: `PxSACT` is latched (`|= Val`) on write but never cleared on slot completion, `PxCMD.ST=0`, or COMRESET, and NCQ `0x60`/`0x61` commands fail with ABRT.
    - *Failure C*: On SMP (`NumVcpus > 1`), each new `PxCI` write unconditionally pushes `PendingDeadlineNs = Now + 40000` forward, starving earlier slots under continuous submissions; and `AhciProcessPortCommands` calls `AhciUpdateIrq` per slot instead of once per batch.
    - *Failure D*: Hardcoding `CSM_GPA_AHCI_ABAR` in `AuroraCsmMmu.c` breaks AHCI if `pci.sys` relocates BAR5 (`00:1F.2` offset `0x24`) inside `[0xC0000000..0xFEBFFFFF]`.
    - *Mitigation*: Set `PxIS.TFES` on all ATA errors and `PxIS.HBDS` on DMA GPA errors; handle `0x60`/`0x61` + SDB FIS (`0xA1` at `FB+0x58`) + `PxIS.SDBS` (bit 3) and clear `PxSACT` on completion/reset/stop; arm `PendingDeadlineNs` only when `PendingCi == 0`; coalesce `AhciUpdateIrq` to once per port command batch; track dynamic `M->AhciMmioBase` in `PciCfgWrite` and `AuroraCsmMmu.c`.

---

## Part 3 — Offline Registry Modifier (`tools/stage/enable_msahci.py`)

21. **`FM-REG-01`: Corrupting a dirty/hibernated or live Windows `SYSTEM` hive**
    - *Failure*: Modifying a hive where `Sequence1 != Sequence2` (unclean shutdown / unapplied `.LOG1`/`.LOG2` transactions) or an image actively locked by a running VM corrupts the Windows registry and causes `STOP 0xC0000218 (REGISTRY_FILE_FAILURE)`.
    - *Mitigation*: Open read-only with `O_NOFOLLOW`, probe POSIX write locks (`F_GETLK`), verify `regf` magic, file size >= `0x2000`, `Sequence1 == Sequence2`, `HiveBinsDataSize` bounds, and valid header XOR checksum (`0x1FC..0x1FF`) before touching a single byte; fail closed on any mismatch.

22. **`FM-REG-02`: Corrupting `hbin` cell layout or forgetting `regf` base-block checksum / sequence update**
    - *Failure*: Naive binary search/replace corrupts unrelated keys; changing `Start` without updating `regf` header checksum (`0x1FC`) makes Windows boot loader reject the entire `SYSTEM` hive (`0xC000000F` / `0xC0000218`).
    - *Mitigation*: Walk the real `regf` -> `RootCellOffset` -> `nk` -> (`lf`/`lh`/`li`/`ri` subkey lists) -> `Select\Current` -> `ControlSet00N\Services\msahci` (and optional `storahci` / `StartOverride\0`) -> `vk` (`Start`, verifying `DataType == REG_DWORD (4)` and `DataLength == 4` inline or cell-backed). Perform an **exact in-place 4-byte DWORD write** (zero cell relocation/resizing!), increment `Sequence1` & `Sequence2` together, recompute the exact Microsoft `regf` XOR checksum (including `0 -> 1` and `0xFFFFFFFF -> 0xFFFFFFFE` edge rules), write via private temp file, preserve a SHA-256-verified backup, and perform full independent read-back verification (plus optional `hivexsh` cross-check) before publishing; automatically roll back if any post-write check fails.

23. **`FM-REG-03`: Unsafe paths, symlinks, `/dev/*`, repo pollution, or unverified rollback**
    - *Failure*: Accepting symlinks, device nodes, or writing backups inside Git repositories violates `tools/stage` fail-closed safety guarantees.
    - *Mitigation*: Match `tools/stage/stage.py` hygiene (`umask 0077`, `O_NOFOLLOW`, reject `/dev/*` and symlinks, refuse outputs/backups inside Git repos, explicit `--rollback` mode verifying SHA-256 restoration of the original hive).
