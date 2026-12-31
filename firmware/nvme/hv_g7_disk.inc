/* SPDX-License-Identifier: MIT
 * Private J516c builds. The guest names one fixed virtual disk.
 * No physical sector numbers or DMA targets come from Windows.
 */
#include "nvme.h"
#include "string.h"
#include "g7_private.h"

extern void aura_sha256(const void *data, size_t size, u8 digest[32]);
#define G7_FIRST (G7_START + 256ULL)
#define G7_LAST  (G7_FIRST + G7_SIZE / 4096ULL - 1)
#define G7_LINE  65536U
_Static_assert(G7_LAST <= G7_END && G7_END < G7_BACKUP && G7_START > 5 &&
               G7_SIZE == (24ULL << 30), "invalid disk binding");

static u8 *g7_scratch;
static bool g7_owned, g7_ready, g7_opened, g7_failed;
static u64 g7_reads;

static bool g7_verify(u64 sector, u32 blocks, const u8 *expected)
{
    u8 digest[32];
    if (!nvme_read_blocks(1, sector, g7_scratch, blocks))
        return false;
    aura_sha256(g7_scratch, blocks * 4096, digest);
    return memcmp(expected, digest, 32) == 0;
}

#ifdef G7_STANDALONE
#include "hv_g7_local.inc"
#else
static u64 g7_high;
void hv_g7_prepare(void)
{
    if (!xfer_device || !hv_csm_power_available() || nvme_session_live() ||
        nvme_fence_active() || g7_scratch)
        return;
    /* Kept for the entire boot, including a failed or late DMA completion. */
    g7_scratch = memalign(16384, G7_LINE);
    if (!g7_scratch || !nvme_init()) {
        printf("G7NVME: init failed\n");
        return;
    }
    g7_owned = true;
    if (!nvme_prepare_io() || !g7_verify(1, 5, g7_primary) ||
        !g7_verify(G7_BACKUP, 5, g7_backup) || !g7_verify(G7_START, 1, g7_seal)) {
        printf("G7NVME: refused disk binding\n");
        return;
    }
    nvme_set_fence(1, G7_FIRST, G7_LAST);
    if (!nvme_fence_active() || !g7_verify(G7_FIRST, 16, g7_boot)) {
        printf("G7NVME: refused boot block\n");
        return;
    }
    g7_ready = true;
    printf("G7NVME: GPT pair, seal and boot verified, 24 GiB read-only fence active\n");
}

bool hv_g7_shutdown(void)
{
    g7_ready = false;
    if (!g7_owned)
        return true;
    bool written = nvme_has_written();
    bool ok = nvme_shutdown();
    printf("G7NVME: reads=%lu high=%lx writes=%u failed=%u shutdown=%u\n",
           g7_reads, g7_high, (unsigned)written, (unsigned)g7_failed, (unsigned)ok);
    return ok && !written;
}

/* Called only with the transfer lock held and a checked window. Fail closed
 * on tag 2, even if initialization failed. Never fall back to a USB disk. */
static void g7_request(struct xfer_dev *dev, u32 cmd)
{
    dev->status = HV_XFER_ST_IO;
    dev->result = 0;
    if (cmd == HV_XFER_CMD_OPEN_BLK)
        dev->size_hi = dev->size_lo = 0;
    if (g7_failed || !g7_ready || !hv_csm_power_available() || !nvme_fence_active() ||
        dev->tag != 2 || dev->win != dev->own_win || dev->win_size != dev->own_size)
        goto fail;
    if (cmd == HV_XFER_CMD_OPEN_BLK && !g7_opened &&
        !memcmp(dev->name, "glass7.hdd", sizeof("glass7.hdd"))) {
        g7_opened = true;
        dev->size_lo = (u32)G7_SIZE;
        dev->size_hi = G7_SIZE >> 32;
        dev->result = dev->size_lo;
        printf("G7NVME: opened local image\n");
    } else if (cmd == HV_XFER_CMD_CLOSE && g7_opened) {
        g7_opened = false;
        g7_ready = false;
        printf("G7NVME: closed reads=%lu high=%lx\n", g7_reads, g7_high);
    } else if (cmd == HV_XFER_CMD_PREAD && g7_opened) {
        u64 pos = ((u64)dev->foff_hi << 32) | dev->foff_lo;
        if (dev->off || dev->len != G7_LINE || dev->win_size < G7_LINE ||
            pos % G7_LINE || pos > G7_SIZE - G7_LINE || !nvme_lock_acquire(10000))
            goto fail;
        bool ok = nvme_read_blocks(1, G7_FIRST + pos / 4096, g7_scratch, 16);
        nvme_lock_release();
        if (!ok)
            goto fail;
        memcpy((void *)dev->win, g7_scratch, G7_LINE);
        dev->result = G7_LINE;
        g7_reads++;
        if (pos > g7_high)
            g7_high = pos;
    } else {
        goto fail;
    }
    dev->status = HV_XFER_ST_OK;
    return;
fail:
    if (!g7_failed)
        printf("G7NVME: refused request cmd=%u len=%u\n", cmd, dev->len);
    g7_failed = true;
}
#endif
