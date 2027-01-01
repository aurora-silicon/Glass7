/* SPDX-License-Identifier: MIT
 * Optional J516c diagnostic pair. Own only the rear-left DRD1's secondary
 * CDC interface. Do not register an Aura proxy or a keyboard input path.
 */
#include "adt.h"
#include "hv_exit_record.h"
#include "usb.h"

#if defined(G7_LIVE_CONTROL) && (!defined(G7_LIVE_STATUS) || defined(G7_RAM_ONLY))
#error "maintenance requires the installed status profile"
#endif

#if defined(G7_LIVE_STATUS)
#if defined(G7_TRIAL_CONSOLE) || defined(G7_TRIAL_CAPTURE)
#error "choose either the status monitor or the disposable COM1 trial"
#endif
#elif !defined(G7_TRIAL_CONSOLE) || !defined(G7_TRIAL_CAPTURE)
#error "pair with the timed COM1 console firmware"
#endif

#ifdef G7_AGX_PRESENT
/* These are the only supported disk/monitor pairs. Require the same
 * timer policy before mapping firmware and after watchdog admission. */
bool hv_g7_present_allowed(bool timed)
{
    if (!hv_standalone_mu_active() || !hv_csm_power_available())
        return false;
#if defined(G7_LIVE_STATUS) && !defined(G7_RAM_ONLY)
    return !timed;
#elif defined(G7_TRIAL_CONSOLE) && defined(G7_RAM_ONLY)
    return timed;
#else
#error "AGX requires installed status or a disposable RAM console"
#endif
}
#endif

static dwc3_dev_t *g7_console;

/* As in the USB proxy profile, do not let Mu bring up the reserved controller
 * as xHCI or reprogram its DART. The ADT helpers index the live tree even when
 * given a copy. Locate name fields there, edit only the byte-identical copy.
 * Preserve offsets, property sizes, phandles and the original host ADT. */
bool hv_g7_console_reserve(u8 *copy, size_t size)
{
    static const char *const names[] = {
        "/arm-io/usb-drd1", "/arm-io/dart-usb1", "/arm-io/atc-phy1",
        "/arm-io/acio1", "/arm-io/acio-cpu1", "/arm-io/dart-acio1",
        "/arm-io/apciec1", "/arm-io/dart-apciec1", "/arm-io/apciec1-piodma",
        "/arm-io/i2c0/hpmBusManager/hpm1", "/arm-io/i2c0/hpmBusManager1/hpm1",
        "/arm-io/i2c3/hpmBusManager0/hpm1", "/arm-io/nub-spmi-a0/hpm1",
        "/arm-io/nub-spmi-a1/hpm1", "/arm-io/atc1-dpxbar", "/arm-io/atc1-dpphy",
        "/arm-io/atc1-dpin0", "/arm-io/atc1-dpin1",
    };
    if (!hv_csm_power_available() || !hv_standalone_mu_active() ||
        iodev_get_opaque(IODEV_USB0 + 1) || g7_console)
        return false;
    for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
        int node = adt_path_offset(adt, names[i]);
        if (node < 0 && i >= 3)
            continue;
        u32 len = 0;
        const u8 *name = node < 0 ? NULL : adt_getprop(adt, node, "name", &len);
        if (!name || len < 2 || (uintptr_t)name < (uintptr_t)adt)
            return false;
        size_t off = (uintptr_t)name - (uintptr_t)adt;
        if (off >= size || len > size - off || memcmp(copy + off, name, len))
            return false;
        copy[off] = '_';
    }
    return true;
}

bool hv_g7_console_start(void)
{
#ifndef G7_LIVE_STATUS
    if (!hv_windows_trial_running())
        return false;
#endif
    if (!hv_csm_power_available() ||
        !hv_standalone_mu_active() || usb_phy_bringup(1))
        return false;
    g7_console = usb_iodev_bringup(1);
    return g7_console != NULL;
}

#ifdef G7_LIVE_STATUS
/* The status HVC only publishes counters. The optional COM1 channel
 * below is separate from status, keyboard input and the Aura proxy. */
void hv_g7_monitor_poll(void)
{
    if (g7_console && g7_ready && !g7_failed && hv_standalone_mu_active() && hv_csm_power_available())
        usb_dwc3_vuart_poll(g7_console);
}

void hv_g7_monitor_sample(u64 instructions, u64 mode, u64 pause_us, u64 gpu, u64 frames, const u64 *power)
{
    if (!g7_console || !g7_ready || g7_failed || !hv_standalone_mu_active() ||
        !hv_csm_power_available() || usb_dwc3_vuart_capacity(g7_console) <= 0)
        return;
    char line[352];
#ifdef G7_AGX_PRESENT
    const char *version = "G7MON2";
#else
    const char *version = "G7MON1";
    UNUSED(gpu);
    UNUSED(frames);
#endif
    int size = snprintf(line, sizeof(line),
        "\n%s insns=%lu width=%u height=%u pause_us=%lu reads=%lu writes=%lu "
        "mask=%u hot=%u pack=%u fan0=%u fan1=%u cores=%u", version,
        instructions, (u32)mode, (u32)(mode >> 32), pause_us, g7_reads, g7_committed,
        (u16)power[0], (u16)power[1], (u16)(power[1] >> 16), (u16)(power[1] >> 32),
        (u16)(power[1] >> 48), (unsigned)!!(power[0] & BIT(48)));
    if (size <= 0 || (size_t)size >= sizeof(line))
        return;
#ifdef G7_AGX_PRESENT
    int extra = snprintf(line + size, sizeof(line) - size,
                         " gpu=%u frames=%u checked=%u",
                         (u32)gpu, (u32)frames, (u32)(frames >> 32));
    if (extra <= 0 || (size_t)extra >= sizeof(line) - size)
        return;
    size += extra;
#endif
    line[size++] = '\n';
    usb_dwc3_vuart_write(g7_console, line, (size_t)size);
}
#endif

#ifdef G7_LIVE_CONTROL
/* Interleaving a status sample with eight-byte COM1 fragments would
 * invalidate replies. Emit only complete maintenance records. The
 * Windows tool and host authenticate them, never the hypervisor. */
static void g7_control_output(u64 data, size_t count)
{
    static char line[384];
    static size_t used;
    while (count--) {
        u8 c = (u8)data;
        data >>= 8;
        if (c == '\n') {
            if (used >= 4 && used < sizeof(line) && !memcmp(line, "G7R ", 4)) {
                line[used++] = '\n';
                if (usb_dwc3_vuart_capacity(g7_console) >= (ssize_t)used)
                    usb_dwc3_vuart_write(g7_console, line, used);
            }
            used = 0;
        } else if (c < 32 || c > 126 || used >= sizeof(line) - 1) {
            used = sizeof(line);
        } else {
            line[used++] = c;
        }
    }
}
#endif

#if defined(G7_TRIAL_CONSOLE) || defined(G7_LIVE_CONTROL)
/* One register in each direction per input poll. No guest address or USB
 * identifier crosses this interface. Only the BSP touches the controller. */
void hv_g7_console_poll(u64 *args)
{
    u64 flags = args[1], data = args[2];
    size_t send = flags & 0xff;
    args[0] = args[1] = args[2] = 0;
    if (!hv_csm_power_available() || !hv_standalone_mu_active() || !g7_console ||
        !g7_ready || g7_failed || send > 8 || flags & ~0x1ffULL)
        return;
#ifdef G7_LIVE_CONTROL
    if (hv_windows_trial_running())
        return;
    usb_dwc3_vuart_poll(g7_console);
    g7_control_output(data, send);
    args[0] = send;
#else
    if (!hv_windows_trial_running())
        return;
    usb_dwc3_vuart_poll(g7_console);
    if (send)
        args[0] = usb_dwc3_vuart_write(g7_console, &data, send);
#endif
    if (flags & 0x100) {
        ssize_t ready = usb_dwc3_can_read(g7_console, CDC_ACM_PIPE_1);
        /* HS read waits for the full request. Never request more than is
         * already queued, with no other reader on this dedicated endpoint. */
        if (ready > 0)
            args[1] = usb_dwc3_read(g7_console, CDC_ACM_PIPE_1, &args[2],
                                    ready > 8 ? 8 : (size_t)ready);
    }
}
#endif
