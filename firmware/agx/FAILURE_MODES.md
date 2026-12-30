# J516c AGX Firmware Self-Test Failure Model

Documented before isolated and E2E testing per `AGENTS.md`. Every mode below
must fail closed before writing GPU MMIO or before advertising a pass.

## 1. Hardware Identity & Profile Mismatches

1. **Wrong SoC or board**: `/chosen/chip-id != 0x6031` or `/chosen/board-id != 0x46`.
   - Must refuse before any MMIO read/write (`identity-refused`).
2. **Non-disposable or multi-CPU boot**: `H->NumVcpus != 1`, `H->UsbHddBlk != NULL`,
   `H->AuraXferBase == 0`, physical storage ISO kind (`ISO_SRC_UEFI_FILE`,
   `ISO_SRC_NTFS_STREAM`, `ISO_SRC_RAW_BLOCKIO`), or network enabled
   (`H->CsmNicEnable || H->HostSnpReady`).
   - Must refuse before ADT walk (`profile-refused`).
3. **Unsupported RTKit firmware revision**: `/arm-io/gfx-asc/iop-gfx-nub0/uuid`
   not in the 4 pinned T6031 G15C UUIDs (`-3514.41.` / 26B123 or `-3514.60.` /
   26C60), OR `gfx-text` binary fails `agxw_g17_fw_text_is_v27_3()` / `"uuid"`
   marker consistency check.
   - InitData layouts differ between v27.2 and v27.3 despite identical segment
     sizes; mismatched layout risks firmware corruption or GPU hang.
   - Must refuse (`unsupported-image` / `unsupported-rtkit`).

## 2. Physical Address, Carveout & Memory-Map Hazards

4. **MMIO window mismatch**: `/arm-io/sgx` != `0x408000000` (len `0x2000000`) or
   `/arm-io/gfx-asc` != `0x40a400000` (len `0x6c000`).
   - Must refuse (`resources` / `G7_AGX_ERR_MMIO_WINDOW`).
5. **iBoot carveout violation**: Any of the 7 carveouts (`gfx-handoff`,
   `gpu-region`, `gfx-shared-region`, `gfx-shared-l2-region`, `gfx-text`,
   `gfx-data`, `gfx-data-shared-ro`) misaligned (< 16 KiB), outside 42-bit DRAM
   `[0x100_0000_0000, 1<<42)`, exceeding size limits, overlapping another
   carveout/MMIO window, or overlapping any UEFI conventional/boot-services RAM
   descriptor in `GetMemoryMap()`.
   - `gfx-data` (`__DATA`) MUST never be mapped or written by the host
     (`gfx_data.cpu == NULL`).
6. **Stage-1 EL1 translation / cacheability mismatch**: `AT S1E1R`/`AT S1E1W` +
   `PAR_EL1` reports a non-identity mapping, read-only fault where writable is
   needed, access-flag fault, or `SetMemoryAttributes(..., EFI_MEMORY_WC |
   EFI_MEMORY_XP)` fails to produce MAIR Normal Non-Cacheable (`0x44`).
   - Must refuse (`mapping-failed` / `wc-failed`); only absent translations
     (Stage-1 Translation Fault L0..L3, `PAR[6:3] == 0b0001`) may be populated.
7. **DMA pool exhaustion or overlap**: `AllocateAlignedReservedPages(1632 MiB)`
   returns NULL, misaligned (< 16 KiB), outside `[1 TiB, 4 TiB)`, or overlaps
   any iBoot carveout.
   - Retained pool MUST NEVER be freed or recycled across errors or guest
     reboots (`EfiReservedMemoryType` persists until host reboot).
   - Must never retry AGX boot twice in the same firmware session (`pool.started`).

## 3. Non-Snooping Coherency & UAT Hazards (T6031)

8. **Missing PoC cache maintenance**: T6031 UAT walker is non-snooping.
   - `agxw_g17_boot_ops.clean_poc` MUST be non-NULL (`G7_AGX_ERR_HOOK_MISSING`).
   - Every UAT page-table write (`table_write`) cleans to PoC (`dc cvac` +
     `dsb sy`) or writes to verified Normal-NC pool followed by `dsb sy`.
   - Render buffers cleaned via `clean_poc` + `barrier` before doorbell; CPU
     readback preceded by `dsb sy` on verified Normal-NC pool.
9. **User VA collision with KMD holes or guard corruption**:
   - Any user VA intersecting KMD Hole 1 `[0x10_0200_0000, 0x10_8000_0000)` or
     KMD Hole 2 `[0x70_0000_0000, 0x71_0000_0000)`, or missing guard pages
     around depth/render spans.
   - Every mapped leaf PTE (266 render / 526 depth) is translated and verified
     both BEFORE TTBAT publication AND AFTER `agxw_g15_job_open()`.
10. **UAT `resolve_page` escaping validated table regions**:
    - `resolve()` must ONLY resolve `res.shared_l2`, `res.pagetables`, or
      allocator-owned `pool.tables[]`, never arbitrary physical RAM.

## 4. G15C Render / ZLS / Shader Encoding Hazards

11. **Forbidden G15C ZLS_CONTROL bit 0 or malformed ZLS fields**:
    - `agxw_g15_job.c` `validate_render_cmd()` does not reject all malformed
      ZLS fields on its own. `g7r_depth_validate_render_cmd()` MUST fail closed
      on: depth command on non-depth session, bit 0 or unsupported ZLS bits,
      NaN `isp_bgobjdepth`, non-15-bit `isp_zls_pixels`, wrong AIL Z32_FLOAT
      stride, stencil/compression/multisample/layered/Z16 flags, or any
      unmapped/non-RW page in the depth UAT range (even when `z_store == 0`,
      because partial ZLS forces Z store on TVB overflow).
12. **Stale / mismatched shader bundle**:
    - `compile_g15c_render.py` records exact SHA-256 of GLSL sources and every
      generated artifact (`g7_render_bundle.h`, `usc_helper.page`, `usc_code.bin`,
      `vit.bin`, AGX3B disassemblies). `compose.py` refuses any digest mismatch.
13. **Floating-point / SIMD / stack-probe codegen in freestanding ARM64**:
    - All freestanding ARM64 C units MUST compile with `-ffreestanding
      -fno-stack-protector -mno-stack-arg-probe -mstrict-align` and emit zero
      `stur qN`, zero `__chkstk`/`___chkstk_ms`, and zero `_fltused`.
14. **Silent pass on stuck / stale buffer**:
    - Render self-test runs 2 passes with inverted foreground/background colors
      (Red-on-Blue then Blue-on-Red) across all `128x128` pixels (`32,768` total)
      so a stuck/zeroed/single-pass buffer cannot accidentally pass.
    - Depth self-test runs 3 passes (LESS occlusion, ALWAYS overwrite control,
      and cross-pass ZLS load with `0.0f` clear trap) checking all `49,152`
      color pixels AND all `49,152` GPU-tiled `Z32_FLOAT` words.

## 5. Runtime Timeout, Fault, Thermal & Guest Isolation Hazards

15. **GPU hang or firmware fault during self-test**:
    - Polling is strictly bounded (`10 s` wall-clock from `CNTPCT_EL0`/`CNTFRQ_EL0`
      and `200,000` polls backstop).
    - Timeout or firmware fault captures GMMU/diag snapshot, calls
      `agxw_g15_job_fail_stop()`, latches `faulted = 1`, logs `[G7AGX]`, and
      powers GPU off via `agxw_g15_boot_gpu_off()`.
16. **GPU left active into guest execution or after exit**:
    - Self-test runs ONCE before `RestartGuest:` and unconditionally calls
      `g7_agx_stop()` before returning. Warm guest reboots never re-enter AGX.
    - Terminal exit paths also call idempotent `g7_agx_stop()` before
      `CloseLegacyPower(H)`.
    - Stage-1 TTBR0 MMIO guard (`>= 0x400000000`) stays 100% active during x86
      guest execution because the GPU is already powered off.
    - `GXP_BUILD_CAPS` stays `0x3u` (`GXP_CAP_GPU` = `0`); no guest IOCTL or
      pointer ever reaches AGX.
17. **Overlay composition & storage/cooling regression**:
    - Composer refuses symlinks, existing output dirs, outputs inside any Git
      repo, tampered Mu `nt5` exports, SMP overlays, radio overlays, and
      already-AGX-patched overlays.
    - Audits all 5 Mu ANS storage defines `FALSE` when `--mu` is supplied.
    - Preserves `// Glass9x cooling reliability patch v1`, `CaptureOff = TRUE`,
      `G9Private = TRUE`, zero live `TempSave`/`TempSend`, zero forbidden SMC
      write tokens, and leaves `AuroraCsmCpu.c`, `AuroraCsmBios.c`,
      `AuroraCsmDevices.c`, `AuroraCsmMachine.h`, and `Glass7Disk.inc`
      byte-for-byte unchanged.
