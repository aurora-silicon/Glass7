/* SPDX-License-Identifier: MIT
 * Standalone J516c only. The bus ranges omit the GPU's reserved DRAM
 * above and below guest RAM. Keep all other iBoot memory inaccessible.
 */
static bool g7_agx_mapped;

bool hv_g7_present_mapped(void)
{
    return g7_agx_mapped;
}

static bool g7_map_agx_regions(u64 mem_top)
{
    static const char *const names[] = {
        "gfx-handoff", "gpu-region", "gfx-shared-region", "gfx-shared-l2-region",
        NULL, "gfx-data", "gfx-data-shared-ro",
    };
    static const u64 sizes[] = {
        SZ_16K, SZ_16K, 0x40000, SZ_16K, 0x60000, 0x12c000, 0x8000,
    };
    u64 bases[ARRAY_SIZE(names)];
    u64 top = ram_base + mem_size_actual;
    u64 fb = cur_boot_args.video.base;
    u64 span = (u64)cur_boot_args.video.stride * cur_boot_args.video.height;
    if (!hv_standalone_mu_active() || chip_id != T6031 || board_id != 0x46 || !adt ||
        !ram_base || top <= ram_base || mem_top <= cur_boot_args.phys_base ||
        mem_top > top || !fb || !span || fb + span < fb)
        return false;
    int sgx = adt_path_offset(adt, "/arm-io/sgx");
    int asc = adt_path_offset(adt, "/arm-io/gfx-asc");
    int nub = adt_path_offset(adt, "/arm-io/gfx-asc/iop-gfx-nub0");
    if (sgx < 0 || asc < 0 || nub < 0)
        return false;
    u32 len = 0;
    const void *segments = adt_getprop(adt, asc, "segment-ranges", &len);
    struct adt_segment_ranges text;
    if (!segments || len < sizeof(text) || len % sizeof(text))
        return false;
    memcpy(&text, segments, sizeof(text));
    /* Mu also checks these IDs and the firmware text header. Do not read
     * additional firmware segments looking for a version string. */
    static const char ids[][37] = {
        "87E2E970-B383-304E-BE0A-9D6888A8379B", "72FEEEBD-EBEE-3556-99FE-9CF5922235F2",
        "8F3FAA9A-E9D9-3C62-A89C-017299736C0E", "EB1A4C78-9AB9-36E9-93E7-E43A4A324BC1",
    };
    const char *id = adt_getprop(adt, nub, "uuid", &len);
    bool known = false;
    if (id && len == sizeof(ids[0]))
        for (size_t i = 0; i < ARRAY_SIZE(ids); ++i)
            known |= !memcmp(id, ids[i], len);
    if (!known)
        return false;

    /* Validate all seven ranges before installing any translation. */
    for (size_t i = 0; i < ARRAY_SIZE(names); ++i) {
        u64 base = text.phys, size = text.size;
        if (names[i]) {
            char key[40];
            snprintf(key, sizeof(key), "%s-base", names[i]);
            if (ADT_GETPROP(adt, sgx, key, &base) != sizeof(base))
                return false;
            snprintf(key, sizeof(key), "%s-size", names[i]);
            if (ADT_GETPROP(adt, sgx, key, &size) != sizeof(size))
                return false;
        }
        if (size != sizes[i] || (base & (SZ_16K - 1)) || base < ram_base ||
            base >= top || size > top - base || hv_j313_overlaps_mcc_carveout(base, size) ||
            (base < fb + span && fb < base + size) ||
            (i < 4 ? base < mem_top : base + size > cur_boot_args.phys_base))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (base < bases[j] + sizes[j] && bases[j] < base + size)
                return false;
        bases[i] = base;
    }
    /* Only the handoff and three UAT regions are writable. Do not map
     * __DATA or __DATA_SHARED_RO. No GPU DMA is directed to the panel. */
    if (hv_map_hw_ro(bases[4], bases[4], sizes[4]) < 0) {
        hv_unmap(bases[4], sizes[4]);
        return false;
    }
    for (size_t i = 0; i < 4; ++i) {
        if (hv_map_hw(bases[i], bases[i], sizes[i]) < 0) {
            for (size_t j = 0; j <= i; ++j)
                hv_unmap(bases[j], sizes[j]);
            hv_unmap(bases[4], sizes[4]);
            return false;
        }
    }
    return true;
}
