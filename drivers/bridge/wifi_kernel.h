/*
 * Private kernel Wi-Fi backend interface invoked by the central Glass7 bridge.
 * Adapted from GlassXP (Acelogic) for Glass7 NT 6.0-6.3 AMD64.
 *
 * Both functions execute synchronously under the bridge's PASSIVE_LEVEL mutex
 * for the single active Wi-Fi owner handle.
 */
#ifndef GLASS7_WIFI_KERNEL_H
#define GLASS7_WIFI_KERNEL_H

NTSTATUS GxpWifi(PVOID buffer, ULONG input, ULONG output, PULONG written);
VOID GxpWifiClose(VOID);

#endif /* GLASS7_WIFI_KERNEL_H */
