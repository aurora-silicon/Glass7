/* SPDX-License-Identifier: MIT
 * Timed bench: no persistent map or data slots, even for a clean restart.
 * The receipt remains in its own reserved area beyond the immutable base.
 */
#include "heapblock.h"
#include "g7_bench.h"
#define G7_RAM_ONLY
#define G7_TRACE (G7_LAST + 1)
#ifdef G7_GZIP_SEED
#include "tinf/tinf.h"
#define G7_RAM_SLOTS 5120U
_Static_assert(sizeof(g7_chunk_hash) == 32 * ((ARRAY_SIZE(g7_line) + 127) / 128),
               "each packed 8 MiB seed chunk needs a digest");
#else
#define G7_RAM_SLOTS 4096U
#endif
#define G7_UNIT 512U

static u8 *g7_tmp;
static u16 g7_tmp_map[G7_SIZE / G7_LINE];
static u32 g7_used;
static u64 g7_committed, g7_hits;
#ifdef G7_CHUNK_SEED
/* Only pre-stage the private lab image while the ESP loader is still
 * available. Never extend the trial's NVMe fence into the COW area. */
_Static_assert(ARRAY_SIZE(g7_line) > 0 && ARRAY_SIZE(g7_line) <= G7_RAM_SLOTS / 2 &&
               sizeof(g7_seed_seal) == 32 && sizeof(g7_seed_hash) == 32 &&
               G7_TRACE + 31 < G7_END, "bad external RAM seed");
extern int rust_load_image(const char *, void **, size_t *, bool *, char *, size_t);
extern void rust_free_image(void *, size_t);
static bool g7_seed_ready;

static bool g7_unpack_chunk(u32 index, u8 *dest, size_t want, const void *image, size_t bytes)
{
#ifdef G7_GZIP_SEED
    /* Authenticate the packed data before decoding it. The full, unpacked
     * seed is checked independently in g7_recover before Windows reads it. */
    if (index >= sizeof(g7_chunk_hash) / 32 || !bytes || bytes > (9U << 20))
        return false;
    u8 digest[32];
    aura_sha256(image, bytes, digest);
    if (memcmp(digest, g7_chunk_hash + index * 32, 32))
        return false;
    unsigned int in = bytes, out = want;
    return tinf_gzip_uncompress(dest, &out, image, &in) == TINF_OK && in == bytes && out == want;
#else
    (void)index;
    if (bytes != want)
        return false;
    memcpy(dest, image, bytes);
    return true;
#endif
}

bool hv_g7_stage_seed(const char *spec)
{
    const char *sep = strchr(spec, ';');
    if (g7_tmp || !sep || sep - spec != 36 || strcmp(sep, ";Glass7/mu.fd") ||
        memcmp(g7_seed_seal, g7_seal, 32))
        return false;
    g7_tmp = heapblock_alloc_aligned(G7_RAM_SLOTS * G7_LINE, SZ_16K);
    if (!g7_tmp)
        return false;

    size_t total = ARRAY_SIZE(g7_line) * G7_LINE;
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
        bool loaded = g7_unpack_chunk((u32)i, g7_tmp + done, want, image, bytes);
        rust_free_image(image, bytes);
        if (!loaded)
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
    for (size_t i = 0; i < ARRAY_SIZE(g7_line); i++) {
        u32 line = g7_line[i];
        if (!line || line >= ARRAY_SIZE(g7_tmp_map) || (i && g7_line[i - 1] >= line))
            return false;
        g7_tmp_map[line] = ++g7_used;
    }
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
