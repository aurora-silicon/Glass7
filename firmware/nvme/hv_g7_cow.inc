/* SPDX-License-Identifier: MIT
 * One writer, one 64 KiB line per transaction. The image and seal never
 * change. A full overlay still has a relocation slot for existing lines.
 * All DMA targets belong to the monitor and survive failed commands.
 */
#define G7_TRACE (G7_LAST + 1)
#define G7_MAP (G7_TRACE + 256)
#define G7_PAGES 1024U
#define G7_ENTRIES 384U
#define G7_DATA (G7_MAP + 2 * G7_PAGES)
#define G7_SLOTS ((G7_END + 1 - G7_DATA) / 16)
#define G7_MAGIC 0x31433747U /* G7C1 */
struct g7_entry {
    u32 slot; /* one-based, zero means read the base */
    u32 checksum;
};
struct g7_page {
    u64 generation;
    u32 index, magic;
    u8 seal[32];
    struct g7_entry entries[G7_ENTRIES];
    u8 padding[944];
    u8 digest[32];
};
_Static_assert(sizeof(struct g7_page) == 4096 && G7_PAGES * G7_ENTRIES == G7_SIZE / G7_LINE &&
               G7_END - G7_START + 1 == (32ULL << 18) && G7_DATA < G7_END &&
               G7_DATA + 16 * G7_SLOTS == G7_END + 1, "bad overlay layout");

static struct g7_page *g7_pages;
static u32 g7_current[G7_PAGES];
static u8 g7_busy[G7_SLOTS + 1];
static u32 g7_next, g7_used;
static u64 g7_committed, g7_hits;

static bool g7_page_valid(const struct g7_page *p, u32 index)
{
    u8 digest[32];
    if (p->magic != G7_MAGIC || p->index != index || !p->generation ||
        memcmp(p->seal, g7_seal, sizeof(p->seal)))
        return false;
    aura_sha256(p, sizeof(*p) - sizeof(digest), digest);
    return !memcmp(p->digest, digest, sizeof(digest));
}

static bool g7_recover(void)
{
    g7_pages = memalign(16384, 2 * G7_PAGES * sizeof(*g7_pages));
    if (!g7_pages)
        return false;
    for (u32 i = 0; i < 2 * G7_PAGES; i += 16) {
        if (!nvme_read_blocks(1, G7_MAP + i, g7_pages + i, 16))
            return false;
    }
    for (u32 i = 0; i < G7_PAGES; i++) {
        const struct g7_page *a = &g7_pages[i], *b = a + G7_PAGES;
        bool av = g7_page_valid(a, i), bv = g7_page_valid(b, i);
        if ((!av && !bv) || (av && bv && a->generation == b->generation))
            return false;
        u32 chosen = !av || (bv && b->generation > a->generation) ? i + G7_PAGES : i;
        g7_current[i] = chosen;
        for (u32 j = 0; j < G7_ENTRIES; j++) {
            struct g7_entry e = g7_pages[chosen].entries[j];
            if (e.slot > G7_SLOTS || g7_busy[e.slot] || (!e.slot && e.checksum))
                return false;
            if (e.slot) {
                g7_busy[e.slot] = 1;
                g7_used++;
            }
        }
    }
    return g7_used < G7_SLOTS;
}

static u32 g7_checksum(void)
{
    u8 digest[32];
    u32 sum;
    aura_sha256(g7_scratch, G7_LINE, digest);
    memcpy(&sum, digest, sizeof(sum));
    return sum;
}

/* Only this range can be written. Never accept a guest-supplied LBA or DMA address. */
static bool g7_publish(u64 lba, const void *data, u32 count)
{
#ifdef G7_TRIAL_CAPTURE
    const u64 first = G7_TRACE;
#else
    const u64 first = G7_MAP;
#endif
    return count && lba >= first && lba <= G7_END && count - 1 <= G7_END - lba &&
           nvme_write_blocks(1, lba, data, count) && nvme_flush(1);
}

static bool g7_transfer(u64 pos, bool write)
{
    if (pos % G7_LINE || pos > G7_SIZE - G7_LINE)
        return false;
    u32 line = pos / G7_LINE;
    u32 page = line / G7_ENTRIES, index = line % G7_ENTRIES;
    u32 active = g7_current[page], other = active ^ G7_PAGES;
    struct g7_page *old = &g7_pages[active], *next = &g7_pages[other];
    struct g7_entry e = old->entries[index];
    if (!write) {
        if (!e.slot)
            return nvme_read_blocks(1, G7_FIRST + pos / 4096, g7_scratch, 16);
        if (!nvme_read_blocks(1, G7_DATA + (e.slot - 1) * 16, g7_scratch, 16) ||
            g7_checksum() != e.checksum)
            return false;
        g7_hits++;
        return true;
    }
    if ((!e.slot && g7_used >= G7_SLOTS - 1) || old->generation == UINT64_MAX)
        return false;
    do {
        g7_next = g7_next % G7_SLOTS + 1;
    } while (g7_busy[g7_next]);

    /* The current page stays live until BOTH flushes succeed. On an
     * ambiguous completion the caller latches failure until a fresh boot. */
    u32 sum = g7_checksum();
    if (!g7_publish(G7_DATA + (g7_next - 1) * 16, g7_scratch, 16))
        return false;
    memcpy(next, old, sizeof(*next));
    next->generation++;
    next->entries[index] = (struct g7_entry){g7_next, sum};
    aura_sha256(next, sizeof(*next) - sizeof(next->digest), next->digest);
    if (!g7_publish(G7_MAP + other, next, 1))
        return false;
    g7_current[page] = other;
    g7_busy[g7_next] = 1;
    if (e.slot)
        g7_busy[e.slot] = 0;
    else
        g7_used++;
    g7_committed++;
    return true;
}
