# Native G15C v2 General-Purpose 3D Render Engine Failure Model (`firmware/agx/render`)

Documented **before** writing any code for Glass7's v2 General-Purpose G15C
3D TA/FS Render Engine (`drivers/graphics/wddm/render3d_abi.h`,
`firmware/agx/render/g7_render3d.h`, `firmware/agx/render/g7_render3d_encode.c`,
`firmware/agx/render/g7_render3d_submit.c`, and
`firmware/agx/render/e2e_render3d_host.c`), per `AGENTS.md`.

Every failure mode below MUST fail closed before mutating UAT tables, before
mutating GPU resource pool residency, before publishing a VDM/PPP/ZLS/PBE/
texture command stream, before ringing a `q_ta`/`q_fs` doorbell, or before
reporting a retired batch sequence or pass.

---

## Architecture Overview

Render3D v2 lifts `firmware/agx/render` beyond the legacy 128×128 opaque-only
single-target triangle path (`g7_render.{h,c}`) and attaches directly to
`VM_present` (the shared single-context 42/42 user UAT VM and `agxw_g17_job`
already hosting `g7_present_submit` and `g7_2d_submit`):

- **Zero VM-switch overhead**: `agxw_g15_job_open_compute()` / `agxw_g15_job_open()`
  already instantiate `q_ta`, `q_fs`, and `q_cp` on the same `agxw_g17_job`
  (`graphics_ready = 1`, `compute_owner = 1`). Sharing `VM_present`'s 42/42 UAT
  eliminates `TTBAT` swaps and `ASID TLBI` between 2D (`g7_2d_submit`),
  present (`g7_present_submit`), and 3D (`g7_render3d_submit`) operations.
- **Zero-copy 2D↔3D surface handoff**: Surfaces resident in `VM_present`
  (either in `G7_2D_POOL_VA` or `G7_3D_RES_POOL_VA`) can be imported/exported
  by GPU VA without CPU round-trips, with explicit cache/coherency handoff
  between `q_cp` (2D) and `q_ta`/`q_fs` (3D).
- **Disjoint, guarded 42/42 VA arenas** (total 8 UAT mapping records, 4 new L3
  tables, 0 new L2 tables; co-resident total `464 + 16 + 9 + 8 = 497 <= 512`
  within `AGXW_KERNEL_UAT_MAX_MAPPINGS`):
  - `G7_3D_VDM_VA`      (`0x10_0090_0000`, 256 KiB, GPU-RW): compact VDM stream, PPP bind states, viewports, varying records, selectors, scissors, depth-bias, OQ scratch (strictly inside Mesa compact `+8 MiB..+32 MiB`, disjoint from legacy `0x10_0080_0000` and KMD Hole 1 `0x10_0200_0000`).
  - `G7_3D_DATA_VA`     (`0x44_0000_0000`,   1 MiB, GPU-RW): per-pass Gen9 PBE descriptors, clear color, VS/PS constant buffers, 8-slot Gen9 Texture + HAL200 Sampler descriptor tables, VIT, rodata, and draw uniform blocks.
  - `G7_3D_RES_POOL_VA` (`0x44_0400_0000`,  64 MiB, GPU-RW, 4 × 16 MiB chunks): 16 KiB-aligned LRU GPU resource pool for RTs (up to 2048×2048), ZLS D32F/S8 buffers, VBs, IBs, and 2D/Cubemap/Volume/Mipmap/BC1-3 textures. (Also accepts a caller-provided shared VM subrange.)
  - `G7_3D_USC_CODE_VA` (`0x100_0040_0000`,  2 MiB, GPU-RO/UX): LRU cache of pinned/attested AGX3B VS/FS/BG/EOT shader containers (sharing `0x100_0000_0000` USC helper page inside the 4 GiB USC window).
  - `G7_3D_IOTO_VA`     (`0x100_0080_0000`, 256 KiB, GPU-RO/UX): 64-byte-aligned per-draw VS/FS/BG/EOT IOTO programs.

---

## 1. Wire ABI, BAR2 MMIO & Guest Command Validation Failures

1. **FM-3D-01 — BAR2 register window collision**:
   - Overlapping WDDM IRQ (`+0x600..+0x60C`), Accel2D (`+0x610..+0x63C`), or
     legacy triangle readback (`+0x700..+0x7FC`) corrupts unrelated MMIO engines.
   - *Mitigation*: Lock `G7_3D_REG_ID` at `+0x640` through `G7_3D_REG_RESET` at
     `+0x67C` with `_Static_assert` bounds checks in `render3d_abi.h`.
2. **FM-3D-02 — Struct ABI skew or floating-point leakage in KMD / freestanding ARM64**:
   - Any `float`/`double` type in `render3d_abi.h`, `g7_render3d.h`, or the
     freestanding C units emits `_fltused` or SSE/FP instructions, breaking
     `-mno-sse -mno-mmx -mno-avx` WDDM KMD builds and freestanding ARM64 UEFI.
   - Implicit padding holes cause mismatched command parsing across MSVC/clang.
   - *Mitigation*: Represent every float as IEEE-754 binary32 `uint32_t` bit
     patterns (`*_bits`), pad every wire struct explicitly to an 8-byte
     multiple with zero-validated padding fields, and enforce `_Static_assert`
     on every struct `sizeof` and critical `offsetof`.
3. **FM-3D-03 — Malformed command buffer header, ring overflow, or truncated ops**:
   - Invalid `magic != G7_RENDER_3D_MAGIC`, wrong `version != 1`,
     `total_bytes < sizeof(G7_3D_CMD_HEADER)`, `total_bytes > G7_3D_RING_MAX_BYTES`
     (`262144`), unaligned `total_bytes` (`& 7 != 0`), mismatched `op_count`,
     trailing garbage after the last op, unknown opcode (`0` or `> 9`), wrong
     `size_bytes` for an opcode, or non-zero reserved/padding fields can cause
     OOB reads or desynchronized decoding.
   - *Mitigation*: Atomic two-phase execution — `g7_3d_validate_batch()` walks
     and validates the entire ring buffer BEFORE any resource pool, UAT, or GPU
     command stream mutation.
4. **FM-3D-04 — Out-of-bounds guest physical addresses (GPA) or integer overflows**:
   - Guest-supplied `gpa + size_bytes` wrapping 64-bit arithmetic, `gpa == 0`
     when a guest backing transfer is required, or `gpa` outside valid guest
     RAM could cause host/firmware memory corruption or crash.
   - *Mitigation*: Overflow-checked `gpa > UINT64_MAX - bytes` in ABI validation
     AND bounds-checked guest copy callback (`g7_render3d_guest_ops`) in the
     submitter; fail closed with `G7_3D_ERR_GUEST_MEM` / `G7_3D_ERR_BOUNDS`.
5. **FM-3D-05 — Non-finite IEEE-754 floats (NaN / +/-Inf) or invalid ranges**:
   - NaN/Inf in viewport (`x/y/w/h/minz/maxz`), `depth_f32_bits` clear depth,
     or inverted depth range (`minz > maxz`, `< 0.0`, `> 1.0`), or non-positive
     viewport width/height corrupts G15C PPP viewport/ZLS state.
   - *Mitigation*: Pure-integer finiteness and total-order checks
     (`g7_3d_f32_bits_finite`, `g7_3d_f32_bits_le`) reject NaN, Inf, negative
     or zero viewport extents, and out-of-`[0,1]` depth bounds before encoding.

---

## 2. UAT Page-Table Alignment, Guard Pages & Slot Exhaustion Failures

6. **FM-3D-06 — 16 KiB UAT granule misalignment or 42-bit VA/PA violation**:
   - Apple G15C UAT operates strictly on 16 KiB (`0x4000`) granules within a
     42-bit physical/user-VA space (`[0x4000, 2^42 - 0x8000)`). Any unaligned
     DMA span, PA >= `2^42`, or VA overlapping KMD Hole 1 (`0x10_0200_0000..
     0x10_8000_0000`) or KMD Hole 2 (`0x70_0000_0000..0x71_0000_0000`) faults
     the GMMU or corrupts RTKit objects.
   - *Mitigation*: Enforce 16 KiB alignment via compile-time `_Static_assert`
     and runtime validation (`agxw_profile_user_range()` + pairwise PA/VA/CPU
     disjointness against `boot->config.regions`, `g15c_text`, `g15c_shared_ro`,
     `lower_root`, and `g7_agx_shared_job`).
7. **FM-3D-07 — `VM_present` UAT mapping-slot or L3 table exhaustion**:
   - `agxw_kernel_uat_mapper` caps `AGXW_KERNEL_UAT_MAX_MAPPINGS = 512` and
     `AGXW_KERNEL_UAT_MAX_TABLES = 256`. With `agxw_g15_job` (464),
     `g7_present` (16), and `g7_2d` (9) already using 489 records, only 23
     records remain.
   - *Mitigation*: Map the 64 MiB resource pool in 16 MiB (1024-page) chunks
     (4 records) and the 4 other arenas in 1 record each (8 records total ->
     `497 <= 512`). Place data/pool arenas in the existing `0x40_0000_0000`
     64 GiB L2 block and USC/IOTO in the existing `0x100_0000_0000` 32 MiB L3
     table (only 4 new L3 tables, 0 new L2 tables).
8. **FM-3D-08 — Missing unmapped guard pages or mapped zero page (`0x100000000`)**:
   - Adjacent mapped pages allow out-of-bounds VDM, vertex, texture, or PBE
     writes to silently corrupt neighbor arenas instead of trapping.
   - *Mitigation*: Leave at least one unmapped 16 KiB guard page before and
     after EVERY Render3D VA arena (and keep `0x100000000` unmapped), and
     verify every guard page returns `NTASI_AGX_UAT_ERR_UNMAPPED` and every
     mapped leaf PTE matches expected PA & GPU R/W/UX permissions at open.
9. **FM-3D-09 — Shared VA subrange aliasing or unmapped external surface import**:
   - Importing a shared 2D surface VA that is not actually mapped RW in
     `VM_present`'s UAT (or overlaps VDM/USC/KMD holes) causes immediate GMMU
     faults.
   - *Mitigation*: Walk `vm->user_vm` with `agxw_kernel_uat_translate()` across
     every 16 KiB page of any imported shared surface or caller-supplied arena
     before accepting it.

---

## 3. Dynamic Tile-Grid Sizing, Arbitrary W×H & PBE Failures

10. **FM-3D-10 — Arbitrary W×H tile-grid / macrotile / merge-upper miscalculation**:
    - Lifting the 128×128 cap up to 2048×2048 (including non-multiple-of-32
      resolutions like `1728×1117` and `640×480`) requires exact G15C tile
      geometry: `tiles_x = ceil(W / 32)`, `tiles_y = ceil(H / 32)`, macrotiles
      `bx = align4(ceil(tiles_x / 4))`, `by = align4(ceil(tiles_y / 4))`,
      `isp_merge_upper_x = round_rne(1.732051 / W)`,
      `isp_merge_upper_y = round_rne(1.732051 / H)`, and exact PPP region clip
      tile bounds `[min_x/32, ceil(max_x/32) - 1]` (clamped to RT tiles).
    - Computing `tiles_x`/`tiles_y` or `tpc_bytes`/`tilemap_bytes` wrong hangs
      the TA tiler or overflows `G15_TPC_BYTES` (16 MiB) / `G15_TILEMAP_BYTES`
      (8 MiB).
    - *Mitigation*: Compute and verify `g7_render3d_tile_geometry` in pure
      64-bit integer arithmetic (`1 <= W <= 2048`, `1 <= H <= 2048`), assert
      `tpc_bytes <= 16 MiB` and `tilemap_bytes <= 8 MiB`, and verify region
      clip max tile >= min tile and `< tiles_x`/`tiles_y`.
11. **FM-3D-11 — Zero-area RT, invalid pitch, or PBE Gen9 descriptor overflow**:
    - `W == 0` or `H == 0`, `W > 2048` or `H > 2048`, `pitch < W * 4`,
      misaligned pitch (`(pitch & 15) != 0` for linear Gen9 PBE),
      `pitch * H > G7_3D_MAX_RT_BYTES` (16 MiB), or unaligned/out-of-range
      `color_va` (`(va & 15) != 0 || va >= (1ULL << 44)`) corrupts EOT stores.
    - *Mitigation*: Fail closed in both `render3d_abi.h` validation and
      `g7_render3d_pack_pbe_gen9()`. Automatically pad GPU-resident linear RT
      stride to 16-byte alignment (while preserving guest pitch on upload/
      readback) when the guest pitch is 4-byte aligned, OR reject unaligned
      direct-VA pitches.
12. **FM-3D-12 — Partial/rect clear over uninitialized RT without load**:
    - Performing a sub-rect `G7_3D_OP_CLEAR` on a color target while discarding
      prior contents via a full-screen BG clear shader loses pixels outside the
      clear rect.
    - *Mitigation*: Distinguish full-RT clears (handled natively by the BG
      clear program + `isp_bgobjdepth`/`isp_bgobjvals`) from partial-rect
      clears (set `LOAD` on the RT/ZLS pass and restrict clear or encode a
      scissored clear pass, or require load preservation).

---

## 4. ZLS Compression / Uncompressed D32F & S8 Alignment Failures

13. **FM-3D-13 — Forbidden G15C ZLS control bits or compressed stencil**:
    - On G15C (`T6031`), `ZLS_CONTROL` bit 0 (`0x1`) is strictly forbidden
      (rejected by Linux drm/asahi and `agxw_g15_job.c`), and compressed
      stencil (`stencil.comp_base != 0`) is rejected by
      `asahi_g15_render_zls_validate()`.
    - *Mitigation*: Emit uncompressed GPU-tiled Z32F (`64×64` 16 KiB tiles) and
      uncompressed GPU-tiled S8 (`128×128` 16 KiB tiles) exclusively; enforce
      `(zls_ctrl & ~G7_3D_ZLS_ALLOWED_MASK) == 0` where bit 0 and compression
      bits are always 0.
14. **FM-3D-14 — ZLS plane alignment, stride, or UAT coverage mismatch**:
    - `agxw_g15_job.c` unconditionally sets `Z_STORE` (bit 19) / `S_STORE`
      (bit 18) in `partial_zls` whenever `depth.base != 0` / `stencil.base != 0`
      (even when `store_enable == 0`) to survive TVB overflows! If any page
      covering the GPU-tiled D32F (`ceil(W/64)*ceil(H/64)*16 KiB`) or S8
      (`ceil(W/128)*ceil(H/128)*16 KiB`) buffer is unmapped or read-only, a TVB
      partial flush immediately faults the GMMU.
    - Furthermore, `depth_base` and `stencil_base` must be 16 KiB-aligned
      (satisfying the 128 B hardware minimum), `isp_zls_pixels` MUST use the
      G15C 15-bit pair `(W - 1) | ((H - 1) << 15)` (not HAL300's 16-bit pair!),
      and `depth_stride` / `stencil_stride` MUST encode `((pages - 1) << 14) | 1`.
    - *Mitigation*: Compute exact D32F + S8 tiled sizes via pure-integer
      helpers, verify both buffers fit the allocated GPU pool slot, and walk
      `vm->user_vm` to confirm GPU-RW leaf PTEs across every backing page
      before submit.
15. **FM-3D-15 — Depth/stencil draw state enabled without bound ZLS target**:
    - Enabling `depth_enable`, `depth_write`, or `stencil_enable` when no depth
      (or depth+stencil) buffer is bound in `G7_3D_OP_BIND_RT` produces
      undefined Z/S hardware reads or `isp_zls_pixels == 0` mismatch.
    - *Mitigation*: Reject draws requesting depth test/write without a bound
      depth target, and reject stencil test/write without a stencil-capable
      format (`D24S8` or `D32F_S8`).

---

## 5. PPP Blend, Depth, Stencil, Cull, Scissor & VDM Draw Encoding Failures

16. **FM-3D-16 — Wrong PPP Pass Type for alpha blend / alpha test / discard**:
    - On G15C/HAL200, setting `Pass Type = Opaque (0)` in `Fragment Control 2`
      while the fragment shader performs alpha blending or `discard` (alpha
      test) enables early hidden-surface removal / overdraw elimination that
      drops background fragments before blending!
    - *Mitigation*: Encode `Secondary Face` word 0 bits `[31:29]` strictly as:
      `0` (Opaque) when `!blend_enable && !alpha_test_enable`, `1` (Translucent)
      when `blend_enable && !alpha_test_enable`, `2` (Punch-through) when
      `!blend_enable && alpha_test_enable`, `3` (Translucent punch-through) when
      `blend_enable && alpha_test_enable`. Also set `Tag write disable` (bit
      21) when `color_write_mask == 0`.
17. **FM-3D-17 — Output/Primary/Secondary PPP cross-record inconsistencies**:
    - Mesa's HAL200 stream validator (`asahi_agx3b_stream_validator.c`) checks
      strict cross-slot invariants:
      - `OUTPUT` overlaps the first 2 words of `PRIMARY_FACE` (`primary_fc`
        triangle-merge disable bit 26 MUST match between `OUTPUT` and
        `PRIMARY_FACE`).
      - `PRIMARY_FACE` MUST keep bits `0x00040200` set (stencil enable bit 18
        stays set with no-op `0x0e000000` front/back stencil when stencil is
        logically disabled).
      - `SECONDARY_FACE` MUST keep bit 9 (`0x200`) set, duplicate front/back
        face2 words identically, and keep word 3 == `0x0001ffff`.
      - `CULL` and `CULL 2` MUST agree on `Rasterizer discard` (bit 17), and
        reserved bits outside `0x00030d83` MUST be 0.
      - `Scissor` extents MUST satisfy `max_x >= min_x && max_y >= min_y`, and
        `min_z <= max_z` in `[0.0, 1.0]`.
    - *Mitigation*: Encode all 8 HAL200 bind slots consistently in
      `encode_draw_state_v2()` and validate generated VDM/PPP streams with
      both our decoder and Mesa's live `asahi_g17p_stream_validate()`.
18. **FM-3D-18 — Indexed VDM draw missing restart header, OOB index range, or U16/U32 mismatch**:
    - On HAL200/G15C, EVERY direct indexed draw (`0x61f00000 | ...`) MUST be
      preceded by the 8-byte VDM State Update restart record (`0x40000001`,
      `restart_index`), MUST split the 48-bit index-buffer VA across
      `header[7:0]` (bits 39:32), `word1` (bits 31:0), and `word6` (bits
      47:40), and MUST encode `size_word = ceil_dwords(remaining_bytes) - 1`.
    - Missing the restart record or passing an index range exceeding the
      resident IB size causes `asahi_g17p_stream_validate()` rejection or GMMU
      OOB vertex fetch.
    - *Mitigation*: Verify `(start_index + index_count) * elem_bytes <= ib->size_bytes`
      using 64-bit math before encoding, emit the mandatory `0x40000001` record
      before every indexed draw, verify IB alignment (`2` for U16, `4` for U32),
      and bound `vertex_count` / `index_count` <= `65536`.
19. **FM-3D-19 — Missing VDM inter-draw barrier or VDM arena overflow**:
    - Overwriting VDM/PPP state or exceeding `G7_3D_MAX_DRAWS` (64) or
      `G7_3D_VDM_STREAM_CAP` corrupts in-flight draws.
    - *Mitigation*: Emit `G7_3D_VDM_BARRIER_G15C` (`0x21000960`) at stream root
      and before every subsequent draw state update, allocate distinct per-draw
      bind/selector/scissor/dbias slots, check remaining VDM stream capacity
      before every draw append, and always terminate with `0xc0000000`.

---

## 6. Texture Descriptor & Sampler Heap Bounds Failures

20. **FM-3D-20 — Invalid texture format/layout combination (e.g. Linear BC1/2/3 or bad cubemap dimensions)**:
    - On G15C Gen9 texture hardware, BC1/BC2/BC3 (`DXT1`/`DXT3`/`DXT5`) MUST
      use `Layout = Twiddled (1)` (hardware rejects linear block-compressed
      textures); Cubemaps MUST have `kind == CUBE`, `depth_or_faces == 6`, and
      square power-of-two/valid `w == h`; `mip_levels` MUST not exceed
      `floor(log2(max(w, h, d))) + 1` (max 12 for 2048).
    - *Mitigation*: Validate format/kind/dimension/mip-count invariants and
      exact byte-size (`g7_3d_tex_mip_bytes()`) at `G7_3D_OP_UPLOAD_TEX`, pack
      the exact 32-byte `Texture Gen9` descriptor (including correct 3-bit
      swizzles for BGRA8/XRGB8/L8/A8/BC1-3, `sRGB` bit 108, `Has levels` bit
      58, `First/Last level` bits 172..179, and 16-byte aligned 44-bit address),
      and write blank all-zero 32-byte descriptors for any unbound texture slot
      (0..7) so stale descriptors are NEVER dereferenced!
21. **FM-3D-21 — Sampler state out-of-range fields or unbound texture reference**:
    - Referencing a `tex_id != 0` that is not uploaded/resident, or invalid
      `addr_u/v/w`, `min/mag/mip_filter`, `max_aniso` (0 or > 16 or non-pow2),
      or `srgb > 1` causes invalid `Sampler HAL200` bitfields or GMMU faults.
    - *Mitigation*: Validate all 8 sampler slots strictly; resolve every
      non-zero `tex_id` to a pinned resident texture in `G7_3D_RES_POOL_VA` (or
      shared `VM_present` surface); pack exact 8-byte `Sampler HAL200` records
      and keep `cmd.sampler_heap = 0, cmd.sampler_count = 0` (using uniform
      resource-pair pointers inside `G7_3D_DATA_VA` as required on G15C).
22. **FM-3D-22 — Texture/sampler table overflow beyond 8 slots or 64-byte alignment breach**:
    - *Mitigation*: Fix the per-draw descriptor table at exactly 8 Texture Gen9
      entries (256 B, 64-B aligned) + 8 Sampler HAL200 entries (64 B, 64-B
      aligned) inside `G7_3D_DATA_VA`, with compile-time `_Static_assert`s
      proving non-overlapping offsets across all `G7_3D_MAX_DRAWS` slots.

---

## 7. Shared `VM_present` Coherence with Accel2D & Resource Cache Failures

23. **FM-3D-23 — Non-snooping ARM64 cache coherency corruption (`dc cvac` / `dc ivac`)**:
    - T6031 G15C does not snoop ARM64 CPU caches. Uploading VB/IB/textures/
      constants/shaders/VDM without `dc cvac + dsb sy` feeds stale RAM to the
      GPU; reading back a rendered RT (`G7_3D_OP_SYNC_READ`) without `dc ivac +
      dsb sy` strictly AFTER proven retirement returns stale cached pixels.
    - *Mitigation*: Align all resource pool slots to 16 KiB (eliminating
      64-byte cache-line false sharing across resources), clean+invalidate the
      resource pool at open, clean PoC on every uploaded resource and VDM/DATA/
      IOTO/USC region before `agxw_g15_job_check_render_vm()`, and invalidate
      strictly after proven retirement before any CPU readback.
24. **FM-3D-24 — 2D↔3D cross-queue hazard without completion barrier**:
    - `g7_2d_submit` runs on `q_cp` while `g7_render3d_submit` runs on
      `q_ta`/`q_fs` inside the same `VM_present` `agxw_g17_job`. Submitting 3D
      work while `q_cp` has in-flight work (or reading a 2D surface whose
      `gpu_dirty`/`cpu_dirty` state is inconsistent) causes race conditions.
    - *Mitigation*: Acquire `g7_agx_shared_job` (or check `job->inflight_count
      == 0 && agxw_g15_job_retirement_proven(job)` in standalone `VM_present`
      mode) on EVERY submit so `q_cp` and `q_ta`/`q_fs` are strictly
      serialized with proven retirement between 2D and 3D handoffs; track
      explicit `cpu_dirty` / `gpu_dirty` / `shared_external` state per surface.
25. **FM-3D-25 — LRU resource cache eviction of a surface/buffer/texture active in the current pass**:
    - Evicting a bound RT, ZLS buffer, VB, IB, or any of the 8 bound textures
      while constructing a pass causes use-after-free in the VDM/PBE/texture
      descriptors!
    - *Mitigation*: Pin EVERY resource referenced by the current batch before
      evicting unpinned LRU entries; flush `gpu_dirty` RTs before eviction;
      fail closed with `G7_3D_ERR_POOL_FULL` (without mutating hardware) if the
      active pass's working set exceeds the 64 MiB resource pool.

---

## 8. Shader Pinning, Attestation Security & USC Isolation Failures

26. **FM-3D-26 — Execution of unpinned, unattested, or arbitrary guest shader binaries**:
    - Allowing a guest to supply raw unverified AGX3B machine code via
      `vs_bc_gpa`/`ps_bc_gpa` would enable arbitrary GPU memory reads/writes
      inside `VM_present` (including reading `g7_present` / `g7_2d` surfaces!).
    - *Mitigation*: Implement a fail-closed pinned/attested shader registry
      (`g7_render3d_register_shader()`). Every `G7_3D_OP_SET_SHADER` MUST match
      a registered, attested `(vs_sha256, ps_sha256)` pair (or attested
      bytecode hash checked against an allowlist of verified AGX3B containers
      with valid `0x0000000e` stop, zero trailing bytes, no zero-page load, and
      valid IOTO template). Unregistered / unattested shader hashes are
      strictly rejected with `G7_3D_ERR_UNPINNED_SHADER` before touching USC
      memory or kicking hardware!
27. **FM-3D-27 — USC container misalignment, code-window overflow, or IOTO corruption**:
    - AGX3B containers require 64-byte aligned entry points with `+0x3c0` lead
      framing and valid 64-byte aligned IOTO programs inside the 4 GiB USC
      window (`[0x100_0000_0000, 0x101_0000_0000)`).
    - *Mitigation*: Enforce 64-byte alignment on all USC shader and IOTO slots,
      validate every registered program bundle (`magic`, `version`, `uvs_size`,
      `counts_32/16`, `ioto_bytes`, container lead `0x3c0`, stop word) at
      registration time, and verify physical DRAM readback after installation.

---

## 9. Timeout, Fault Recovery & Lifecycle Failures

28. **FM-3D-28 — GPU hang, thermal watchdog starvation, or WDDM TDR breach**:
    - Unbounded polling stalls Aura's ~1.05 s SMC cooling loop and triggers
      Windows WDDM 2.0 s TDR.
    - *Mitigation*: Enforce bounded deadlines (`2.0 s` startup / `45,000` polls;
      `500 ms` steady-state / `12,000` polls; `10 us` fast polls for first 2 ms
      then `50 us` steps), matching `g7_render_submit` and `g7_2d_submit`.
29. **FM-3D-29 — Stale retirement, unexpected IDLE, TTBAT drift, or generation exhaustion**:
    - Accepting `AGXW_G17_JOB_SERVICE_IDLE` while work is in flight, mismatched
      `retired_tag`, TTBAT drift, or exceeding `0xfffffeff` generations risks
      silent DMA corruption.
    - *Mitigation*: Fail closed via `terminal_fault()` (capturing GMMU/diag
      snapshot, calling `agxw_g15_job_fail_stop()`, propagating fault to
      `vm.shared` / `g7_present_mark_faulted()`, latching `faulted = 1`,
      incrementing `fault_count`, setting `G7_3D_STATUS_FAULT`).
30. **FM-3D-30 — Reset while busy or post-close submit**:
    - Writing `G7_3D_REG_RESET` (`"RST3"`) while hardware is mid-flight, or
      submitting after `g7_render3d_close()`, could corrupt retained firmware
      queues.
    - *Mitigation*: Software reset (`g7_render3d_reset()`) only clears soft
      resource/pipeline/error state when hardware is idle and not terminally
      faulted (terminal hardware/GMMU faults remain latched until reboot,
      refusing unsafe re-use); `g7_render3d_close()` is idempotent, checks
      zero in-flight work, retains UAT/DMA mappings, and leaves GPU power-off
      strictly to parent `g7_agx_stop()`.

---

## 10. Qualification Boundary

Offline compilation (`clang --target=aarch64-windows-msvc -ffreestanding -O2
-Wall -Werror` + symbol/codegen audit for zero `_fltused`, zero `__chkstk`,
zero `stur qN`) and the host E2E harness (`e2e_render3d_host.c` exercising real
42/42 UAT page-table walks, real `agxw_g15_job`, real Mesa AGX3B stream/aux/
ZLS/packet/VDM validators, arbitrary resolutions up to 2048×2048, indexed +
non-indexed draws, depth+stencil, alpha blending, 8 textures including DXT1/3/5
+ mipmaps + cubemaps, shared-VM 2D↔3D surface handoff, and negative/fuzz
rejection cases) verify ABI/encoder/UAT/validator/state-machine correctness
with `executed_on_device: false`. Live J516c silicon execution requires a
subsequent hardware trial.
