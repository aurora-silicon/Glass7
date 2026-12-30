/*
 * Private kernel DCP panel backend interface invoked by the central Glass7 bridge.
 * Adapted from GlassXP (Acelogic) for Glass7 NT 6.0-6.3 AMD64.
 *
 * All entry points execute synchronously at PASSIVE_LEVEL under the bridge's
 * central mutex; GxpPanelStep additionally enforces a single exclusive owner.
 */
#ifndef GLASS7_PANEL_KERNEL_H
#define GLASS7_PANEL_KERNEL_H

NTSTATUS GxpPanelStatus(PVOID buffer, ULONG output, PULONG written);
NTSTATUS GxpPanelStep(PVOID buffer, ULONG input, ULONG output, PULONG written);
VOID GxpPanelClose(VOID);

#endif /* GLASS7_PANEL_KERNEL_H */
