/* SPDX-License-Identifier: MIT
 * Optional J516c diagnostic pair. Own only the rear-left DRD1's secondary
 * CDC interface. Do not register an Aura proxy or a keyboard input path.
 */
#include "adt.h"
#include "usb.h"

#if defined(G7_LIVE_STATUS)
#if defined(G7_TRIAL_CONSOLE) || defined(G7_TRIAL_CAPTURE)
#error "choose either the status monitor or the disposable COM1 trial"
#endif
#elif !defined(G7_TRIAL_CONSOLE) || !defined(G7_TRIAL_CAPTURE)
#error "pair with the timed COM1 console firmware"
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
/* Installed desktops publish counters only. No host-to-guest byte path,
 * proxy, disk capture, guest addresses or arbitrary UART traffic. */
void hv_g7_monitor_poll(void)
{
    if (g7_console && g7_ready && !g7_failed && hv_standalone_mu_active() && hv_csm_power_available())
        usb_dwc3_vuart_poll(g7_console);
}

void hv_g7_monitor_sample(u64 instructions, u64 mode, u64 pause_us, const u64 *power)
{
    if (!g7_console || !g7_ready || g7_failed || !hv_standalone_mu_active() ||
        !hv_csm_power_available() || usb_dwc3_vuart_capacity(g7_console) <= 0)
        return;
    char line[288];
    int size = snprintf(line, sizeof(line),
        "\nG7MON1 insns=%lu width=%u height=%u pause_us=%lu reads=%lu writes=%lu "
        "mask=%u hot=%u pack=%u fan0=%u fan1=%u cores=%u\n",
        instructions, (u32)mode, (u32)(mode >> 32), pause_us, g7_reads, g7_committed,
        (u16)power[0], (u16)power[1], (u16)(power[1] >> 16), (u16)(power[1] >> 32),
        (u16)(power[1] >> 48), (unsigned)!!(power[0] & BIT(48)));
    if (size > 0 && (size_t)size < sizeof(line))
        usb_dwc3_vuart_write(g7_console, line, (size_t)size);
}
#else
/* One register in each direction per input poll. No guest address or USB
 * identifier crosses this interface. Only the BSP touches the controller. */
void hv_g7_console_poll(u64 *args)
{
    u64 flags = args[1], data = args[2];
    size_t send = flags & 0xff;
    args[0] = args[1] = args[2] = 0;
    if (!hv_csm_power_available() || !hv_standalone_mu_active() || !g7_console ||
        !g7_ready || g7_failed || !hv_windows_trial_running() || send > 8 || flags & ~0x1ffULL)
        return;
    usb_dwc3_vuart_poll(g7_console);
    if (send)
        args[0] = usb_dwc3_vuart_write(g7_console, &data, send);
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
