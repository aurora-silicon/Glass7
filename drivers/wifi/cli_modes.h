/*
 * Bounded noninteractive /status and /scan CLI modes and command-line parser
 * for Glass7 G7WIFI.EXE (NT 6.0-6.3 x64).
 *
 * Privacy & safety invariants:
 * - Freestanding C99 module (compiled into both G7WIFI.EXE and e2e_host_test).
 * - Never sends OP_JOIN or OP_DISCONNECT; never switches networks unattended.
 * - Never saves, reads, or prompts for credentials.
 * - Never emits SSIDs, BSSIDs, IP addresses, MAC addresses, gateway/DHCP/DNS
 *   addresses, adapter GUIDs, hostnames, or raw firmware strings; all emitted
 *   values are closed static enums or integer counts/signal levels.
 */
#ifndef GLASS7_WIFI_CLI_MODES_H
#define GLASS7_WIFI_CLI_MODES_H

#include "dhcp_status.h"

/* Command-line invocation modes */
#define G7_CMD_NORMAL     0
#define G7_CMD_TRAY       1
#define G7_CMD_TRAYTEST   2
#define G7_CMD_INVALID    3
#define G7_CMD_RADIOTEST  4
#define G7_CMD_STATUS     5
#define G7_CMD_SCAN       6

/* Bounded noninteractive exit codes */
#define G7_CLI_OK                         0
#define G7_CLI_CONNECTED_NO_DHCP          1
#define G7_CLI_ERR_ARGS                   2
#define G7_CLI_NOT_CONNECTED              3
#define G7_CLI_RADIO_OFFLINE              4
#define G7_CLI_STATUS_TIMEOUT             5
#define G7_CLI_STATUS_IO                  6

#define G7_CLI_ERR_BRIDGE_NO_DRIVER       13
#define G7_CLI_ERR_BRIDGE_IN_USE          14
#define G7_CLI_ERR_BRIDGE_ACCESS_DENIED   15
#define G7_CLI_ERR_BRIDGE_UNAVAILABLE     16
#define G7_CLI_ERR_BRIDGE_IO              17
#define G7_CLI_ERR_OUTPUT                 18

#define G7_CLI_SCAN_ASSOC_UNSUPPORTED     40
#define G7_CLI_SCAN_IOCTL_FAILED          41
#define G7_CLI_SCAN_ABORTED               42
#define G7_CLI_SCAN_TIMEOUT               43
#define G7_CLI_SCAN_FAILED                44
#define G7_CLI_SCAN_BRIDGE_ERROR          45
#define G7_CLI_SCAN_DISRUPTED             46
#define G7_CLI_SCAN_POST_STATUS_FAILED    47
#define G7_CLI_SCAN_INVALID_GEN           48

typedef struct {
    unsigned int (*now_ms)(void);
    void (*sleep_ms)(unsigned int ms);
    int (*emit)(const char *text); /* Returns 1 on success (or headless), 0 on write error */

    int (*bridge_open)(void);
    int (*bridge_send)(int op, int x, int y, const char *text);
    int (*bridge_poll)(char *generation, char *status, char *networks);
    int (*bridge_cancel)(void);
    void (*bridge_close)(void);
    int (*bridge_last_error)(void);

    void (*dhcp_query)(G7DhcpSummary *out);
} G7CliHooks;

int g7wifi_parse_cmdline(const char *cmdline);
int g7cli_run_status(const G7CliHooks *hooks);
int g7cli_run_scan(const G7CliHooks *hooks);

#endif /* GLASS7_WIFI_CLI_MODES_H */
