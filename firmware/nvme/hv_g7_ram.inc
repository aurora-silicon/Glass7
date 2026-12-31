/* SPDX-License-Identifier: MIT
 * Timed bench: no persistent map or data slots, even for a clean restart.
 * The receipt remains in its own reserved area beyond the immutable base.
 */
#include "heapblock.h"
#include "g7_bench.h"
#define G7_RAM_ONLY
#define G7_TRACE (G7_LAST + 1)
#define G7_RAM_SLOTS 4096U
#define G7_UNIT 512U

static u8 *g7_tmp;
static u16 g7_tmp_map[G7_SIZE / G7_LINE];
static u32 g7_used;
static u64 g7_committed, g7_hits;
#ifdef G7_CHUNK_SEED
/* Only pre-stage the private lab image while the ESP loader is still
 * available. Never extend the trial's NVMe fence into the COW area. */
#ifdef G7_SPARSE_SLOTS
#define G7_SEED_SLOTS G7_SPARSE_SLOTS
#define G7_SPARSE_BIT 0x8000U
_Static_assert(ARRAY_SIZE(g7_line) == ARRAY_SIZE(g7_pages) &&
               ARRAY_SIZE(g7_line) < G7_SPARSE_BIT && G7_RAM_SLOTS < G7_SPARSE_BIT,
               "bad sparse line count");
#else
#define G7_SEED_SLOTS ARRAY_SIZE(g7_line)
#endif
_Static_assert(G7_SEED_SLOTS > 0 && G7_SEED_SLOTS <= G7_RAM_SLOTS / 2 &&
               sizeof(g7_seed_seal) == 32 && sizeof(g7_seed_hash) == 32 &&
               G7_TRACE + 31 < G7_END, "bad external RAM seed");
extern int rust_load_image(const char *, void **, size_t *, bool *, char *, size_t);
extern void rust_free_image(void *, size_t);
static bool g7_seed_ready;

bool hv_g7_stage_seed(const char *spec)
{
    const char *sep = strchr(spec, ';');
    if (g7_tmp || !sep || sep - spec != 36 || strcmp(sep, ";Glass7/mu.fd") ||
        memcmp(g7_seed_seal, g7_seal, 32))
        return false;
    g7_tmp = heapblock_alloc_aligned(G7_RAM_SLOTS * G7_LINE, SZ_16K);
    if (!g7_tmp)
        return false;

    size_t total = G7_SEED_SLOTS * G7_LINE;
    for (size_t done = 0, i = 0; done < total; ++i) {
        char path[64];
        void *image = NULL;
        size_t bytes = 0;
        size_t want = total - done;
        if (want > (8U << 20))
            want = 8U << 20;
        int len = snprintf(path, sizeof(path), "%.36s;Glass7/G7S%02u.BIN", spec, (u32)i);
        if (len <= 0 || (size_t)len >= sizeof(path) ||
            rust_load_image(path, &image, &bytes, NULL, NULL, 0) || !image)
            return false;
        if (bytes == want)
            memcpy(g7_tmp + done, image, bytes);
        rust_free_image(image, bytes);
        if (bytes != want)
            return false;
        done += bytes;
    }
    g7_seed_ready = true;
    return true;
}

static bool g7_reserve_ram(void)
{
    return g7_seed_ready && g7_tmp;
}

static bool g7_seed_lines(void)
{
    if (!g7_reserve_ram() || g7_used)
        return false;
#ifdef G7_SPARSE_SLOTS
    u32 pages = 0;
#endif
    for (size_t i = 0; i < ARRAY_SIZE(g7_line); i++) {
        u32 line = g7_line[i];
        if (!line || line >= ARRAY_SIZE(g7_tmp_map) || (i && g7_line[i - 1] >= line))
            return false;
#ifdef G7_SPARSE_SLOTS
        if (g7_pages[i].first != pages || !g7_pages[i].mask)
            return false;
        pages += __builtin_popcount(g7_pages[i].mask);
        g7_tmp_map[line] = G7_SPARSE_BIT | i;
#else
        g7_tmp_map[line] = ++g7_used;
#endif
    }
#ifdef G7_SPARSE_SLOTS
    if ((pages + 15) / 16 != G7_SEED_SLOTS)
        return false;
    g7_used = G7_SEED_SLOTS;
#endif
    return true;
}
#else
_Static_assert(sizeof(g7_seed) == ARRAY_SIZE(g7_sector) * G7_UNIT &&
               ARRAY_SIZE(g7_sector) <= 512 && ARRAY_SIZE(g7_sector) > 0 &&
               sizeof(g7_seed_seal) == 32 && sizeof(g7_seed_hash) == 32 &&
               G7_TRACE + 31 < G7_END, "bad bench seed");

static bool g7_reserve_ram(void)
{
    if (g7_tmp || memcmp(g7_seed_seal, g7_seal, 32))
        return false;
    g7_tmp = heapblock_alloc_aligned(G7_RAM_SLOTS * G7_LINE, SZ_16K);
    return g7_tmp != NULL;
}

static bool g7_seed_lines(void)
{
    if (!g7_tmp || g7_used)
        return false;
    for (size_t i = 0; i < ARRAY_SIZE(g7_sector); i++) {
        u64 pos = (u64)g7_sector[i] * G7_UNIT;
        if (pos < G7_LINE || pos > G7_SIZE - G7_UNIT || (i && g7_sector[i] <= g7_sector[i - 1]))
            return false;
        u32 line = pos / G7_LINE;
        if (!g7_tmp_map[line]) {
            if (!nvme_read_blocks(1, G7_FIRST + line * 16, g7_tmp + g7_used * G7_LINE, 16))
                return false;
            g7_tmp_map[line] = ++g7_used;
        }
        memcpy(g7_tmp + (g7_used - 1) * G7_LINE + pos % G7_LINE, g7_seed + i * G7_UNIT, G7_UNIT);
    }
    return true;
}
#endif

static bool g7_recover(void)
{
    if (!g7_seed_lines())
        return false;
    u8 hash[32];
    aura_sha256(g7_tmp, g7_used * G7_LINE, hash);
    return !memcmp(hash, g7_seed_hash, sizeof(hash));
}

static bool g7_publish(u64 lba, const void *data, u32 count)
{
    return ((lba == G7_TRACE && count == 1) || (lba == G7_TRACE + 16 && count == 16)) &&
           nvme_write_blocks(1, lba, data, count) && nvme_flush(1);
}

static bool g7_transfer(u64 pos, bool write)
{
    if (!g7_tmp || pos % G7_LINE || pos > G7_SIZE - G7_LINE)
        return false;
    u32 line = pos / G7_LINE;
    u16 slot = g7_tmp_map[line];
#ifdef G7_SPARSE_SLOTS
    /* A packed line is immutable. Merge its changed pages with the sealed
     * base on read. The first full-line write gets a separate RAM slot. */
    if (slot & G7_SPARSE_BIT) {
        u32 i = slot & ~G7_SPARSE_BIT;
        if (i >= ARRAY_SIZE(g7_pages) || g7_line[i] != line)
            return false;
        if (!write) {
            u32 mask = g7_pages[i].mask;
            u32 page = g7_pages[i].first;
            if (mask != 0xffff && !nvme_read_blocks(1, G7_FIRST + pos / 4096, g7_scratch, 16))
                return false;
            for (u32 j = 0; j < 16; j++)
                if (mask & (1U << j))
                    memcpy(g7_scratch + 4096 * j, g7_tmp + 4096 * page++, 4096);
            g7_hits++;
            return true;
        }
        slot = 0;
    }
#endif
    if (write) {
        if (!slot) {
            if (g7_used >= G7_RAM_SLOTS)
                return false;
            g7_tmp_map[line] = slot = ++g7_used;
        }
        memcpy(g7_tmp + (slot - 1) * G7_LINE, g7_scratch, G7_LINE);
        g7_committed++;
    } else if (slot) {
        memcpy(g7_scratch, g7_tmp + (slot - 1) * G7_LINE, G7_LINE);
        g7_hits++;
    } else {
        return nvme_read_blocks(1, G7_FIRST + pos / 4096, g7_scratch, 16);
    }
    return true;
}
