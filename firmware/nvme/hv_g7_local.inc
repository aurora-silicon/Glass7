/* SPDX-License-Identifier: MIT
 * Private, paired, no-proxy build only. The local transfer channel serves
 * the machine's own trackpad blob and a single copy-on-write disk.
 */
#include "hv_g7_cow.inc"
#include "g7_payload.h"

#if defined(G7_TRIAL_CONSOLE) && !defined(G7_RAM_ONLY)
#error "USB console requires the disposable RAM disk patch"
#endif

static bool g7_trackpad, g7_served;
static u32 g7_initial;

bool hv_g7_match(const void *image, size_t bytes)
{
    u8 digest[32];
    if (!hv_csm_power_available() || bytes != G7_MU_BYTES)
        return false;
    aura_sha256(image, bytes, digest);
    return !memcmp(digest, g7_mu_sha, sizeof(digest));
}

bool hv_g7_prepare(void)
{
    if (!xfer_device || !hv_standalone_mu_active() || !hv_csm_power_available() ||
        nvme_session_live() || nvme_fence_active() || g7_scratch)
        return false;
    g7_scratch = memalign(16384, G7_LINE);
    if (!g7_scratch || !nvme_init())
        return false;
    g7_owned = true;
    if (!nvme_prepare_io() || !g7_verify(1, 5, g7_primary) ||
        !g7_verify(G7_BACKUP, 5, g7_backup) || !g7_verify(G7_START, 1, g7_seal) ||
        !g7_verify(G7_FIRST, 16, g7_boot))
        return false;
    nvme_set_fence(1, G7_FIRST, G7_END);
    if (!nvme_fence_active() || !g7_recover())
        return false;
    g7_initial = g7_used;
    g7_ready = true;
    xfer_device->features |= BIT(30);
    printf("G7NVME: local overlay ready, %u lines in use\n", g7_used);
    return true;
}

#ifdef G7_TRIAL_CAPTURE
static u64 g7_io_ticks[2], g7_peak_ticks[2];

/* Bounded development boots only. Keep this receipt in the private slice,
 * independent of both map banks. The normal build does not persist UART. */
static bool g7_trace(const char *ring, u32 total, bool final)
{
    u32 len = total < G7_LINE ? total : G7_LINE;
    u32 start = total >= G7_LINE ? total % G7_LINE : 0;
    memset(g7_scratch, 0, G7_LINE);
    memcpy(g7_scratch, ring + start, len - start);
    memcpy(g7_scratch + len - start, ring, start);
    if (!g7_publish(G7_TRACE + 16, g7_scratch, 16))
        return false;
    memset(g7_scratch, 0, 4096);
    snprintf((char *)g7_scratch, 4096,
             "G7BOOT1 final=%u failed=%u opened=%u mtp=%u reads=%lu writes=%lu hits=%lu "
             "before=%u after=%u serial=%u read_us=%lu write_us=%lu max_read_us=%lu max_write_us=%lu\n",
             (unsigned)final, (unsigned)g7_failed, (unsigned)g7_opened, (unsigned)g7_served,
             g7_reads, g7_committed, g7_hits, g7_initial, g7_used, total,
             ticks_to_usecs(g7_io_ticks[0]), ticks_to_usecs(g7_io_ticks[1]),
             ticks_to_usecs(g7_peak_ticks[0]), ticks_to_usecs(g7_peak_ticks[1]));
    return g7_publish(G7_TRACE, g7_scratch, 1);
}
#endif

bool hv_g7_shutdown(const char *ring, u32 total)
{
    if (!g7_owned)
        return true;
#ifdef G7_TRIAL_CAPTURE
    if (g7_ready && !g7_failed && !g7_trace(ring, total, true))
        printf("G7NVME: receipt failed\n");
#else
    UNUSED(ring);
    UNUSED(total);
#endif
    g7_ready = false;
    return nvme_shutdown();
}

static void g7_request(struct xfer_dev *dev, u32 cmd)
{
    dev->status = HV_XFER_ST_IO;
    dev->result = 0;
    if (cmd == HV_XFER_CMD_OPEN_BLK)
        dev->size_hi = dev->size_lo = 0;
    if (g7_failed || !g7_ready || !hv_csm_power_available() || !nvme_fence_active() ||
        dev->win != dev->own_win || dev->win_size != dev->own_size)
        goto fail;
    if (dev->tag == 1) {
        if (cmd == HV_XFER_CMD_OPEN_BLK && !g7_trackpad) {
            if (memcmp(dev->name, "tpmtfw-j516c.bin", sizeof("tpmtfw-j516c.bin"))) {
                dev->status = -2; /* optional ISO absent */
                return;
            }
            g7_trackpad = true;
            dev->size_lo = dev->result = sizeof(g7_touch);
        } else if (cmd == HV_XFER_CMD_PREAD && g7_trackpad && !dev->off &&
                   !dev->foff_hi && !dev->foff_lo && dev->len == sizeof(g7_touch) &&
                   dev->len <= dev->win_size) {
            memcpy((void *)dev->win, g7_touch, dev->len);
            dev->result = dev->len;
            g7_served = true;
        } else if (cmd == HV_XFER_CMD_CLOSE && g7_trackpad) {
            g7_trackpad = false;
        } else {
            goto fail;
        }
    } else if (dev->tag != 2) {
        goto fail;
    } else if (cmd == HV_XFER_CMD_OPEN_BLK && !g7_opened && g7_served &&
               !memcmp(dev->name, "glass7.hdd", sizeof("glass7.hdd"))) {
        g7_opened = true;
        dev->size_lo = dev->result = (u32)G7_SIZE;
        dev->size_hi = G7_SIZE >> 32;
    } else if (cmd == HV_XFER_CMD_CLOSE && g7_opened) {
        g7_opened = false;
    } else if ((cmd == HV_XFER_CMD_PREAD || cmd == HV_XFER_CMD_PUT) && g7_opened) {
        bool write = cmd == HV_XFER_CMD_PUT;
        u64 pos = ((u64)dev->foff_hi << 32) | dev->foff_lo;
#ifdef G7_TRIAL_CAPTURE
        u64 started = get_ticks();
#endif
        if (dev->off || dev->len != G7_LINE || dev->win_size < G7_LINE ||
            !nvme_lock_acquire(10000))
            goto fail;
        if (write)
            memcpy(g7_scratch, (const void *)dev->win, G7_LINE);
        bool ok = g7_transfer(pos, write);
        nvme_lock_release();
        if (!ok)
            goto fail;
        if (!write) {
            memcpy((void *)dev->win, g7_scratch, G7_LINE);
            g7_reads++;
        }
#ifdef G7_TRIAL_CAPTURE
        u64 elapsed = get_ticks() - started;
        g7_io_ticks[write] += elapsed;
        if (elapsed > g7_peak_ticks[write])
            g7_peak_ticks[write] = elapsed;
#endif
        dev->result = G7_LINE;
    } else {
        goto fail;
    }
    dev->status = HV_XFER_ST_OK;
    return;
fail:
    g7_failed = true;
    printf("G7NVME: session stopped on command %u\n", cmd);
}
