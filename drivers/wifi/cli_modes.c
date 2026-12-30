/*
 * Bounded noninteractive /status and /scan CLI modes and command-line parser
 * for Glass7 G7WIFI.EXE (NT 6.0-6.3 x64).
 */
#include "bridge.h"
#include "cli_modes.h"
#include "wifi_logic.h"

#define G7_CLI_STATUS_DEADLINE_MS      15000u
#define G7_CLI_SCAN_DEADLINE_MS        55000u
#define G7_CLI_PRE_STATUS_DEADLINE_MS  10000u
#define G7_CLI_POST_STATUS_DEADLINE_MS 10000u
#define G7_CLI_SCAN_OP_DEADLINE_MS     36000u
#define G7_CLI_POLL_SLEEP_MS              20u
#define G7_CLI_SCAN_SETTLE_MS            250u
#define G7_CLI_STATUS_SCAN_RETRIES          3

enum cli_scan_result {
    CLI_SCAN_NONE = 0,
    CLI_SCAN_OK,
    CLI_SCAN_PARTIAL,
    CLI_SCAN_ASSOC_UNSUPPORTED,
    CLI_SCAN_IOCTL_FAILED,
    CLI_SCAN_ABORTED,
    CLI_SCAN_TIMEOUT,
    CLI_SCAN_FAILED,
    CLI_SCAN_BRIDGE_ERROR,
    CLI_SCAN_INVALID_GEN,
    CLI_SCAN_OFFLINE
};

/* Kept in .bss so stack frames stay small (< 4 KiB) and easy to scrub on exit. */
static char g_cli_gen[2048];
static char g_cli_status[256];
static char g_cli_nets[4096];
static WifiNetEntry g_cli_entries[WIFI_MAX_NETWORKS];

static void cli_zero(void *ptr, unsigned int len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

static char cli_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c;
}

static int cli_token_eq_ci(const char *start, const char *end, const char *lit) {
    const char *p = start;
    while (p < end && *lit) {
        if (cli_lower(*p) != cli_lower(*lit)) return 0;
        ++p;
        ++lit;
    }
    return (p == end && *lit == '\0') ? 1 : 0;
}

static int cli_str_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        ++a;
        ++b;
    }
    return (*a == *b) ? 1 : 0;
}

static int cli_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    while (*prefix) {
        if (*s++ != *prefix++) return 0;
    }
    return 1;
}

static void cli_str_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (i < cap - 1 && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

static void cli_append_str(char *dst, int cap, int *pos, const char *src) {
    if (!dst || !pos || !src || cap <= 0) return;
    while (*src && *pos < cap - 1) {
        dst[(*pos)++] = *src++;
    }
    dst[*pos] = '\0';
}

static void cli_append_int(char *dst, int cap, int *pos, int val) {
    char tmp[16];
    int n = 0;
    unsigned int mag;
    if (!dst || !pos || cap <= 0) return;
    if (val < 0) {
        if (*pos < cap - 1) dst[(*pos)++] = '-';
        mag = (unsigned int)(-(val + 1)) + 1u;
    } else {
        mag = (unsigned int)val;
    }
    if (mag == 0u) {
        tmp[n++] = '0';
    } else {
        while (mag != 0u && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (mag % 10u));
            mag /= 10u;
        }
    }
    while (n > 0 && *pos < cap - 1) {
        dst[(*pos)++] = tmp[--n];
    }
    dst[*pos] = '\0';
}

static int cli_emit_kv_str(const G7CliHooks *hooks, const char *key, const char *val) {
    char line[128];
    int pos = 0;
    line[0] = '\0';
    cli_append_str(line, (int)sizeof(line), &pos, key);
    cli_append_str(line, (int)sizeof(line), &pos, "=");
    cli_append_str(line, (int)sizeof(line), &pos, val);
    cli_append_str(line, (int)sizeof(line), &pos, "\r\n");
    return hooks->emit(line);
}

static int cli_emit_kv_int(const G7CliHooks *hooks, const char *key, int val) {
    char line[128];
    int pos = 0;
    line[0] = '\0';
    cli_append_str(line, (int)sizeof(line), &pos, key);
    cli_append_str(line, (int)sizeof(line), &pos, "=");
    cli_append_int(line, (int)sizeof(line), &pos, val);
    cli_append_str(line, (int)sizeof(line), &pos, "\r\n");
    return hooks->emit(line);
}

static int cli_map_bridge_open_err(int err) {
    switch (err) {
    case BRIDGE_ERR_NO_DRIVER:     return G7_CLI_ERR_BRIDGE_NO_DRIVER;
    case BRIDGE_ERR_IN_USE:        return G7_CLI_ERR_BRIDGE_IN_USE;
    case BRIDGE_ERR_ACCESS_DENIED: return G7_CLI_ERR_BRIDGE_ACCESS_DENIED;
    case BRIDGE_ERR_UNAVAILABLE:   return G7_CLI_ERR_BRIDGE_UNAVAILABLE;
    default:                       return G7_CLI_ERR_BRIDGE_IO;
    }
}

static const char *cli_wifi_state_name(int status_kind) {
    switch (status_kind) {
    case WIFI_ST_CONNECTED:             return "CONNECTED";
    case WIFI_ST_JOINING:               return "JOINING";
    case WIFI_ST_SCANNING:              return "SCANNING";
    case WIFI_ST_DISCONNECTED_PLAIN:    return "DISCONNECTED";
    case WIFI_ST_DISCONNECTED_TEMP:     return "LINK_LOST";
    case WIFI_ST_DISCONNECTED_SECURITY: return "LINK_LOST";
    case WIFI_ST_AUTH_FAIL:             return "DISCONNECTED";
    case WIFI_ST_RADIO_OFFLINE:         return "OFFLINE";
    default:                            return "DISCONNECTED";
    }
}

static const char *cli_scan_result_name(int res) {
    switch (res) {
    case CLI_SCAN_OK:                return "OK";
    case CLI_SCAN_PARTIAL:           return "PARTIAL";
    case CLI_SCAN_ASSOC_UNSUPPORTED: return "ASSOC_UNSUPPORTED";
    case CLI_SCAN_IOCTL_FAILED:      return "IOCTL_FAILED";
    case CLI_SCAN_ABORTED:           return "ABORTED";
    case CLI_SCAN_TIMEOUT:           return "TIMEOUT";
    case CLI_SCAN_FAILED:            return "FAILED";
    case CLI_SCAN_BRIDGE_ERROR:      return "BRIDGE_ERROR";
    case CLI_SCAN_INVALID_GEN:       return "INVALID_GEN";
    case CLI_SCAN_OFFLINE:           return "OFFLINE";
    default:                         return "ERROR";
    }
}

static int cli_hooks_valid(const G7CliHooks *h) {
    return (h && h->now_ms && h->sleep_ms && h->emit &&
            h->bridge_open && h->bridge_send && h->bridge_poll &&
            h->bridge_cancel && h->bridge_close && h->bridge_last_error &&
            h->dhcp_query)
               ? 1
               : 0;
}

static int cli_exec_op_bounded(const G7CliHooks *hooks, int op,
                               unsigned int start_all, unsigned int max_all_ms,
                               unsigned int op_timeout_ms) {
    unsigned int op_start;

    /* Hard safety guard: noninteractive CLI modes NEVER send JOIN or DISCONNECT. */
    if (op != WIFI_OP_STATUS && op != WIFI_OP_SCAN) {
        return BRIDGE_POLL_ERR_IO;
    }

    cli_zero(g_cli_gen, (unsigned int)sizeof(g_cli_gen));
    cli_zero(g_cli_status, (unsigned int)sizeof(g_cli_status));
    cli_zero(g_cli_nets, (unsigned int)sizeof(g_cli_nets));

    if ((unsigned int)(hooks->now_ms() - start_all) >= max_all_ms) {
        return BRIDGE_POLL_ERR_TIMEOUT;
    }

    if (!hooks->bridge_send(op, 0, 0, "")) {
        return BRIDGE_POLL_ERR_IO;
    }

    op_start = hooks->now_ms();
    for (;;) {
        int r = hooks->bridge_poll(g_cli_gen, g_cli_status, g_cli_nets);
        if (r != BRIDGE_POLL_PENDING) {
            return r;
        }
        if ((unsigned int)(hooks->now_ms() - op_start) >= op_timeout_ms ||
            (unsigned int)(hooks->now_ms() - start_all) >= max_all_ms) {
            (void)hooks->bridge_cancel();
            return BRIDGE_POLL_ERR_TIMEOUT;
        }
        hooks->sleep_ms(G7_CLI_POLL_SLEEP_MS);
    }
}

static int cli_emit_dhcp_fields(const G7CliHooks *hooks, const G7DhcpSummary *dhcp) {
    if (!cli_emit_kv_str(hooks, "DHCP_VERDICT", dhcp_verdict_code(dhcp->verdict))) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_ADAPTERS", dhcp->adapter_count)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_LINK_UP", dhcp->link_up_count)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_ENABLED", dhcp->dhcp_enabled_count)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_LEASED", dhcp->dhcp_leased_count)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_STATIC", dhcp->static_count)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_APIPA", dhcp->apipa_count)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_GATEWAY", dhcp->gateway_count > 0 ? 1 : 0)) return 0;
    if (!cli_emit_kv_int(hooks, "DHCP_DNS", dhcp->dns_count > 0 ? 1 : 0)) return 0;
    return 1;
}

static void cli_scrub_all(void) {
    cli_zero(g_cli_gen, (unsigned int)sizeof(g_cli_gen));
    cli_zero(g_cli_status, (unsigned int)sizeof(g_cli_status));
    cli_zero(g_cli_nets, (unsigned int)sizeof(g_cli_nets));
    cli_zero(g_cli_entries, (unsigned int)sizeof(g_cli_entries));
}

int g7wifi_parse_cmdline(const char *cmdline) {
    const char *p = cmdline;
    int saw_tray = 0;
    int saw_traytest = 0;
    int saw_radiotest = 0;
    int saw_status = 0;
    int saw_scan = 0;
    int extra_tokens = 0;
    int total_modes;

    if (!p) return G7_CMD_NORMAL;

    /* Skip executable name token (quoted or unquoted). */
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '"') {
        ++p;
        while (*p && *p != '"') ++p;
        if (*p == '"') ++p;
    } else {
        while (*p && *p != ' ' && *p != '\t') ++p;
    }

    while (*p) {
        const char *start;
        const char *end;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        start = p;
        if (*p == '"') {
            ++start;
            ++p;
            while (*p && *p != '"') ++p;
            end = p;
            if (*p == '"') ++p;
        } else {
            while (*p && *p != ' ' && *p != '\t') ++p;
            end = p;
        }

        if (end > start && (*start == '/' || *start == '-')) {
            if (cli_token_eq_ci(start + 1, end, "status")) {
                ++saw_status;
                continue;
            }
            if (cli_token_eq_ci(start + 1, end, "scan")) {
                ++saw_scan;
                continue;
            }
            if (cli_token_eq_ci(start + 1, end, "radiotest")) {
                ++saw_radiotest;
                continue;
            }
            if (cli_token_eq_ci(start + 1, end, "traytest")) {
                ++saw_traytest;
                continue;
            }
            if (cli_token_eq_ci(start + 1, end, "tray")) {
                ++saw_tray;
                continue;
            }
        }
        ++extra_tokens;
    }

    if (extra_tokens != 0) {
        return G7_CMD_INVALID;
    }

    total_modes = saw_status + saw_scan + saw_radiotest + saw_traytest + saw_tray;
    if (total_modes == 0) return G7_CMD_NORMAL;
    if (total_modes != 1) return G7_CMD_INVALID;

    if (saw_status) return G7_CMD_STATUS;
    if (saw_scan) return G7_CMD_SCAN;
    if (saw_radiotest) return G7_CMD_RADIOTEST;
    if (saw_traytest) return G7_CMD_TRAYTEST;
    return G7_CMD_TRAY;
}

int g7cli_run_status(const G7CliHooks *hooks) {
    G7DhcpSummary dhcp;
    WifiParsedStatus st;
    const char *bridge_state = "OK";
    const char *wifi_state = "OFFLINE";
    const char *wifi_sec = "NONE";
    int wifi_connected = 0;
    int wifi_has_rssi = 0;
    int wifi_bars_val = 0;
    int wifi_rssi_dbm = 0;
    int rc_code = G7_CLI_NOT_CONNECTED;
    int bridge_opened = 0;
    int emit_ok = 1;
    unsigned int start_all;

    if (!cli_hooks_valid(hooks)) return G7_CLI_ERR_BRIDGE_IO;

    cli_zero(&dhcp, (unsigned int)sizeof(dhcp));
    cli_zero(&st, (unsigned int)sizeof(st));
    cli_scrub_all();
    start_all = hooks->now_ms();

    if (!hooks->bridge_open()) {
        int berr = hooks->bridge_last_error();
        bridge_state = bridge_error_code_name(berr);
        wifi_state = "OFFLINE";
        rc_code = cli_map_bridge_open_err(berr);
    } else {
        int poll_res = BRIDGE_POLL_ERR_IO;
        int attempt;
        bridge_opened = 1;

        for (attempt = 0; attempt <= G7_CLI_STATUS_SCAN_RETRIES; ++attempt) {
            poll_res = cli_exec_op_bounded(hooks, WIFI_OP_STATUS,
                                           start_all, G7_CLI_STATUS_DEADLINE_MS,
                                           G7_CLI_STATUS_DEADLINE_MS);
            if (poll_res != BRIDGE_POLL_STATUS) {
                break;
            }
            wifi_parse_status(g_cli_status, &st);
            if (st.kind != WIFI_ST_SCANNING || attempt == G7_CLI_STATUS_SCAN_RETRIES) {
                break;
            }
            if ((unsigned int)(hooks->now_ms() - start_all) + 500u >= G7_CLI_STATUS_DEADLINE_MS) {
                break;
            }
            hooks->sleep_ms(500u);
        }

        if (poll_res == BRIDGE_POLL_ERR_TIMEOUT) {
            wifi_state = "TIMEOUT";
            rc_code = G7_CLI_STATUS_TIMEOUT;
        } else if (poll_res != BRIDGE_POLL_STATUS) {
            wifi_state = "ERROR";
            rc_code = G7_CLI_STATUS_IO;
        } else {
            wifi_state = cli_wifi_state_name(st.kind);
            if (st.kind == WIFI_ST_CONNECTED) {
                wifi_connected = 1;
                wifi_sec = wifi_sec_code_name(st.sec);
                if (st.has_rssi) {
                    int bars = wifi_calc_bars(st.rssi_dbm);
                    if (bars >= 1 && bars <= 4) {
                        wifi_has_rssi = 1;
                        wifi_bars_val = bars;
                        wifi_rssi_dbm = st.rssi_dbm;
                    }
                }
            } else if (st.kind == WIFI_ST_RADIO_OFFLINE) {
                rc_code = G7_CLI_RADIO_OFFLINE;
            } else {
                rc_code = G7_CLI_NOT_CONNECTED;
            }
        }
    }

    if (bridge_opened) {
        hooks->bridge_close();
    }

    hooks->dhcp_query(&dhcp);

    if (wifi_connected) {
        rc_code = (dhcp.verdict == G7_DHCP_LEASED)
                      ? G7_CLI_OK
                      : G7_CLI_CONNECTED_NO_DHCP;
    }

    /* Scrub all parsed SSIDs and bridge buffers before emitting strictly safe fields. */
    cli_zero(&st, (unsigned int)sizeof(st));
    cli_scrub_all();

    emit_ok = emit_ok && cli_emit_kv_str(hooks, "G7WIFI_MODE", "STATUS");
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "BRIDGE_STATE", bridge_state);
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "WIFI_STATE", wifi_state);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_CONNECTED", wifi_connected);
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "WIFI_SECURITY", wifi_sec);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_HAS_RSSI", wifi_has_rssi);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_BARS", wifi_bars_val);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_RSSI_DBM", wifi_has_rssi ? wifi_rssi_dbm : 0);
    emit_ok = emit_ok && cli_emit_dhcp_fields(hooks, &dhcp);

    if (!emit_ok) return G7_CLI_ERR_OUTPUT;
    return rc_code;
}

int g7cli_run_scan(const G7CliHooks *hooks) {
    G7DhcpSummary dhcp;
    WifiParsedStatus pre_st;
    WifiParsedStatus post_st;
    char pre_ssid[WIFI_MAX_SSID_BUF];
    char scan_clean[256];
    const char *bridge_state = "OK";
    const char *wifi_state = "OFFLINE";
    const char *wifi_sec = "NONE";
    const char *link_preserved_str = "NA";
    int wifi_connected = 0;
    int wifi_has_rssi = 0;
    int wifi_bars_val = 0;
    int wifi_rssi_dbm = 0;
    int pre_connected = 0;
    int pre_sec = WIFI_SEC_UNSUPPORTED;
    int scan_result = CLI_SCAN_BRIDGE_ERROR;
    int scan_gen = 0;
    int scan_total = 0;
    int scan_wpa2 = 0;
    int scan_open = 0;
    int scan_wpa3 = 0;
    int scan_other = 0;
    int scan_connected_seen = 0;
    int post_status_failed = 0;
    int link_preserved = 1;
    int bridge_opened = 0;
    int rc_code = G7_CLI_SCAN_BRIDGE_ERROR;
    int emit_ok = 1;
    unsigned int start_all;

    if (!cli_hooks_valid(hooks)) return G7_CLI_ERR_BRIDGE_IO;

    cli_zero(&dhcp, (unsigned int)sizeof(dhcp));
    cli_zero(&pre_st, (unsigned int)sizeof(pre_st));
    cli_zero(&post_st, (unsigned int)sizeof(post_st));
    cli_zero(pre_ssid, (unsigned int)sizeof(pre_ssid));
    cli_zero(scan_clean, (unsigned int)sizeof(scan_clean));
    cli_scrub_all();
    start_all = hooks->now_ms();

    if (!hooks->bridge_open()) {
        int berr = hooks->bridge_last_error();
        bridge_state = bridge_error_code_name(berr);
        wifi_state = "OFFLINE";
        scan_result = CLI_SCAN_BRIDGE_ERROR;
        rc_code = cli_map_bridge_open_err(berr);
    } else {
        int pre_poll;
        bridge_opened = 1;

        /* Step 1: Pre-scan OP_STATUS to capture baseline link state (never logged). */
        pre_poll = cli_exec_op_bounded(hooks, WIFI_OP_STATUS,
                                       start_all, G7_CLI_SCAN_DEADLINE_MS,
                                       G7_CLI_PRE_STATUS_DEADLINE_MS);
        if (pre_poll == BRIDGE_POLL_STATUS) {
            wifi_parse_status(g_cli_status, &pre_st);
            wifi_state = cli_wifi_state_name(pre_st.kind);
            if (pre_st.kind == WIFI_ST_CONNECTED) {
                pre_connected = 1;
                pre_sec = pre_st.sec;
                cli_str_copy(pre_ssid, (int)sizeof(pre_ssid), pre_st.ssid);
                wifi_connected = 1;
                wifi_sec = wifi_sec_code_name(pre_st.sec);
                if (pre_st.has_rssi) {
                    int bars = wifi_calc_bars(pre_st.rssi_dbm);
                    if (bars >= 1 && bars <= 4) {
                        wifi_has_rssi = 1;
                        wifi_bars_val = bars;
                        wifi_rssi_dbm = pre_st.rssi_dbm;
                    }
                }
            }
        } else if (pre_poll == BRIDGE_POLL_ERR_TIMEOUT) {
            wifi_state = "TIMEOUT";
        } else {
            wifi_state = "ERROR";
        }

        if (pre_poll == BRIDGE_POLL_STATUS && pre_st.kind == WIFI_ST_RADIO_OFFLINE) {
            scan_result = CLI_SCAN_OFFLINE;
            rc_code = G7_CLI_RADIO_OFFLINE;
        } else if (pre_poll != BRIDGE_POLL_STATUS) {
            scan_result = CLI_SCAN_BRIDGE_ERROR;
            rc_code = (pre_poll == BRIDGE_POLL_ERR_TIMEOUT)
                          ? G7_CLI_STATUS_TIMEOUT
                          : G7_CLI_STATUS_IO;
        } else {
            /* Step 2: Issue ONE bounded OP_SCAN (zero JOIN, zero DISCONNECT). */
            int scan_poll = cli_exec_op_bounded(hooks, WIFI_OP_SCAN,
                                                start_all, G7_CLI_SCAN_DEADLINE_MS,
                                                G7_CLI_SCAN_OP_DEADLINE_MS);
            if (scan_poll == BRIDGE_POLL_LIST) {
                int i;
                int partial;
                wifi_sanitize_text(g_cli_status, scan_clean, (int)sizeof(scan_clean));
                partial = cli_starts_with(scan_clean, "scan timeout");
                scan_gen = wifi_parse_generation(g_cli_gen);
                scan_total = wifi_parse_networks(g_cli_nets, g_cli_entries, WIFI_MAX_NETWORKS);

                for (i = 0; i < scan_total; ++i) {
                    if (g_cli_entries[i].sec == WIFI_SEC_WPA2) ++scan_wpa2;
                    else if (g_cli_entries[i].sec == WIFI_SEC_OPEN) ++scan_open;
                    else if (g_cli_entries[i].sec == WIFI_SEC_WPA3) ++scan_wpa3;
                    else ++scan_other;

                    if (pre_connected && pre_ssid[0] &&
                        g_cli_entries[i].sec == pre_sec &&
                        cli_str_eq(g_cli_entries[i].ssid, pre_ssid)) {
                        scan_connected_seen = 1;
                    }
                }

                if (scan_gen <= 0) {
                    scan_result = CLI_SCAN_INVALID_GEN;
                } else {
                    scan_result = partial ? CLI_SCAN_PARTIAL : CLI_SCAN_OK;
                }
            } else if (scan_poll == BRIDGE_POLL_STATUS) {
                wifi_sanitize_text(g_cli_status, scan_clean, (int)sizeof(scan_clean));
                if (wifi_status_is_scan_assoc_unsupported(scan_clean)) {
                    scan_result = CLI_SCAN_ASSOC_UNSUPPORTED;
                } else if (cli_str_eq(scan_clean, "escan ioctl failed")) {
                    scan_result = CLI_SCAN_IOCTL_FAILED;
                } else if (cli_str_eq(scan_clean, "scan aborted")) {
                    scan_result = CLI_SCAN_ABORTED;
                } else if (cli_str_eq(scan_clean, "scan timeout")) {
                    scan_result = CLI_SCAN_TIMEOUT;
                } else {
                    scan_result = CLI_SCAN_FAILED;
                }
            } else {
                scan_result = CLI_SCAN_BRIDGE_ERROR;
            }

            /* Step 3: Mandatory post-scan OP_STATUS guard whenever pre-scan was connected. */
            if (pre_connected) {
                int post_poll;
                if ((unsigned int)(hooks->now_ms() - start_all) + G7_CLI_SCAN_SETTLE_MS <
                    G7_CLI_SCAN_DEADLINE_MS) {
                    hooks->sleep_ms(G7_CLI_SCAN_SETTLE_MS);
                }
                post_poll = cli_exec_op_bounded(hooks, WIFI_OP_STATUS,
                                                start_all, G7_CLI_SCAN_DEADLINE_MS,
                                                G7_CLI_POST_STATUS_DEADLINE_MS);
                if (post_poll != BRIDGE_POLL_STATUS) {
                    post_status_failed = 1;
                    link_preserved = 0;
                    link_preserved_str = "0";
                    wifi_state = (post_poll == BRIDGE_POLL_ERR_TIMEOUT) ? "TIMEOUT" : "ERROR";
                    wifi_connected = 0;
                    wifi_sec = "NONE";
                    wifi_has_rssi = 0;
                    wifi_bars_val = 0;
                    wifi_rssi_dbm = 0;
                } else {
                    wifi_parse_status(g_cli_status, &post_st);
                    wifi_state = cli_wifi_state_name(post_st.kind);
                    if (post_st.kind == WIFI_ST_CONNECTED &&
                        post_st.sec == pre_sec &&
                        cli_str_eq(post_st.ssid, pre_ssid)) {
                        link_preserved = 1;
                        link_preserved_str = "1";
                        wifi_connected = 1;
                        wifi_sec = wifi_sec_code_name(post_st.sec);
                        if (post_st.has_rssi) {
                            int bars = wifi_calc_bars(post_st.rssi_dbm);
                            if (bars >= 1 && bars <= 4) {
                                wifi_has_rssi = 1;
                                wifi_bars_val = bars;
                                wifi_rssi_dbm = post_st.rssi_dbm;
                            } else {
                                wifi_has_rssi = 0;
                                wifi_bars_val = 0;
                                wifi_rssi_dbm = 0;
                            }
                        } else {
                            wifi_has_rssi = 0;
                            wifi_bars_val = 0;
                            wifi_rssi_dbm = 0;
                        }
                    } else {
                        link_preserved = 0;
                        link_preserved_str = "0";
                        wifi_connected = (post_st.kind == WIFI_ST_CONNECTED) ? 1 : 0;
                        wifi_sec = wifi_connected ? wifi_sec_code_name(post_st.sec) : "NONE";
                        wifi_has_rssi = 0;
                        wifi_bars_val = 0;
                        wifi_rssi_dbm = 0;
                        if (wifi_connected && post_st.has_rssi) {
                            int bars = wifi_calc_bars(post_st.rssi_dbm);
                            if (bars >= 1 && bars <= 4) {
                                wifi_has_rssi = 1;
                                wifi_bars_val = bars;
                                wifi_rssi_dbm = post_st.rssi_dbm;
                            }
                        }
                    }
                }
            }

            /* Classify deterministic bounded exit code. */
            if (post_status_failed) {
                rc_code = G7_CLI_SCAN_POST_STATUS_FAILED;
            } else if (pre_connected && !link_preserved) {
                rc_code = G7_CLI_SCAN_DISRUPTED;
            } else {
                switch (scan_result) {
                case CLI_SCAN_OK:
                case CLI_SCAN_PARTIAL:
                    rc_code = G7_CLI_OK;
                    break;
                case CLI_SCAN_ASSOC_UNSUPPORTED:
                    rc_code = G7_CLI_SCAN_ASSOC_UNSUPPORTED;
                    break;
                case CLI_SCAN_IOCTL_FAILED:
                    rc_code = G7_CLI_SCAN_IOCTL_FAILED;
                    break;
                case CLI_SCAN_ABORTED:
                    rc_code = G7_CLI_SCAN_ABORTED;
                    break;
                case CLI_SCAN_TIMEOUT:
                    rc_code = G7_CLI_SCAN_TIMEOUT;
                    break;
                case CLI_SCAN_FAILED:
                    rc_code = G7_CLI_SCAN_FAILED;
                    break;
                case CLI_SCAN_INVALID_GEN:
                    rc_code = G7_CLI_SCAN_INVALID_GEN;
                    break;
                default:
                    rc_code = G7_CLI_SCAN_BRIDGE_ERROR;
                    break;
                }
            }
        }
    }

    if (bridge_opened) {
        hooks->bridge_close();
    }

    hooks->dhcp_query(&dhcp);

    /* Scrub all transient SSIDs, scan lists, and firmware status buffers before output. */
    cli_zero(&pre_st, (unsigned int)sizeof(pre_st));
    cli_zero(&post_st, (unsigned int)sizeof(post_st));
    cli_zero(pre_ssid, (unsigned int)sizeof(pre_ssid));
    cli_zero(scan_clean, (unsigned int)sizeof(scan_clean));
    cli_scrub_all();

    emit_ok = emit_ok && cli_emit_kv_str(hooks, "G7WIFI_MODE", "SCAN");
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "BRIDGE_STATE", bridge_state);
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "WIFI_STATE", wifi_state);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_CONNECTED", wifi_connected);
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "WIFI_SECURITY", wifi_sec);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_HAS_RSSI", wifi_has_rssi);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_BARS", wifi_bars_val);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "WIFI_RSSI_DBM", wifi_has_rssi ? wifi_rssi_dbm : 0);
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "SCAN_RESULT", cli_scan_result_name(scan_result));
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_GEN", scan_gen);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_TOTAL", scan_total);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_WPA2", scan_wpa2);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_OPEN", scan_open);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_WPA3", scan_wpa3);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_OTHER", scan_other);
    emit_ok = emit_ok && cli_emit_kv_int(hooks, "SCAN_CONNECTED_SEEN", scan_connected_seen);
    emit_ok = emit_ok && cli_emit_kv_str(hooks, "SCAN_LINK_PRESERVED", link_preserved_str);
    emit_ok = emit_ok && cli_emit_dhcp_fields(hooks, &dhcp);

    if (!emit_ok) return G7_CLI_ERR_OUTPUT;
    return rc_code;
}
