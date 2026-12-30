/*
 * Host-emulated end-to-end verification harness for Glass7 G7WIFI.EXE.
 *
 * Written against FAILURE_MODES.md and the GXP_IOCTL_WIFI (\\.\Glass7) ABI.
 * Exercises verbatim production modules together:
 *   bridge.c + wifi_logic.c + dhcp_status.c + cli_modes.c + radiotest.c
 * over:
 *   - A simulated NT METHOD_BUFFERED single-owner \\.\Glass7 kernel bridge
 *     enforcing the exact GXP_WIFI_ABI_VERSION=1 struct sizes and G9WB wire
 *     protocol;
 *   - A simulated IPHLPAPI provider (GetAdaptersInfo / GetIfEntry /
 *     GetPerAdapterInfo) with heap scrub verification.
 *
 * Uses synthetic test networks, synthetic test passphrases, and synthetic RFC
 * documentation/private IPs only; no hardware, live Wi-Fi, Keychain, or media.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>
#include <iphlpapi.h>
#include "gxp.h"
#include "wifi_abi.h"
#include "bridge.h"
#include "wifi_logic.h"
#include "dhcp_status.h"
#include "cli_modes.h"
#include "radiotest.h"

/* -------------------------------------------------------------------------- */
/* Test bookkeeping                                                           */
/* -------------------------------------------------------------------------- */

static int g_checks = 0;
static int g_failures = 0;
static int g_scenarios = 0;

static void check_cond(int cond, const char *id, const char *msg, int line) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        fprintf(stderr, "FAIL [%s] line %d: %s\n", id, line, msg);
    }
}

#define CHECK(id, cond, msg) check_cond((cond) ? 1 : 0, (id), (msg), __LINE__)

/* -------------------------------------------------------------------------- */
/* Simulated \\.\Glass7 kernel bridge + G9WB reply engine                     */
/* -------------------------------------------------------------------------- */

typedef struct {
    int pending_polls;
    uint32_t kind;
    char gen[64];
    char status[GXP_WIFI_STATUS_CAP];
    char networks[GXP_WIFI_NETWORKS_CAP];
    int corrupt_kind;
    int corrupt_seq;
    int corrupt_size;
    int fill_unterminated;
} ScriptedReply;

typedef struct {
    int driver_loaded;
    int access_allowed;
    int g9wb_available;
    int other_owner_active;
    int handle_open;
    int stale_pending_on_open;
    int pending;
    uint32_t seq;
    uint32_t active_op;
    DWORD tick_ms;
    DWORD last_error;

    /* Telemetry */
    int open_calls;
    int close_calls;
    int probe_calls;
    int cancel_calls;
    int scan_sends;
    int status_sends;
    int join_sends;
    int disconnect_sends;
    int invalid_path_calls;
    int abi_violations;
    int last_join_x;
    int last_join_y;
    char last_join_pass[65];

    /* Reply queue or single reply */
    ScriptedReply queue[16];
    int q_head;
    int q_count;
    ScriptedReply current;
    int current_loaded;
    int force_bad_send_seq;
    int force_send_fail_err;
} SimBridge;

static SimBridge g_drv;

static void drv_reset(void) {
    memset(&g_drv, 0, sizeof(g_drv));
    g_drv.driver_loaded = 1;
    g_drv.access_allowed = 1;
    g_drv.g9wb_available = 1;
    g_drv.tick_ms = 1000u;
}

static void drv_push_reply(int pending_polls, uint32_t kind,
                           const char *gen, const char *status, const char *nets) {
    ScriptedReply *r;
    if (g_drv.q_count >= 16) return;
    r = &g_drv.queue[g_drv.q_count++];
    memset(r, 0, sizeof(*r));
    r->pending_polls = pending_polls;
    r->kind = kind;
    if (gen) strncpy(r->gen, gen, sizeof(r->gen) - 1);
    if (status) strncpy(r->status, status, sizeof(r->status) - 1);
    if (nets) strncpy(r->networks, nets, sizeof(r->networks) - 1);
}

static void drv_clear_replies(void) {
    g_drv.q_head = 0;
    g_drv.q_count = 0;
    g_drv.current_loaded = 0;
}

static int drv_bytes_zero(const unsigned char *b, unsigned int s, unsigned int e) {
    unsigned int i;
    for (i = s; i < e; ++i) {
        if (b[i] != 0u) return 0;
    }
    return 1;
}

HANDLE CreateFileA(LPCSTR path, DWORD access, DWORD share, LPVOID sa,
                   DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)access; (void)share; (void)sa; (void)disp; (void)flags; (void)tmpl;
    ++g_drv.open_calls;
    if (!path || strcmp(path, "\\\\.\\Glass7") != 0) {
        ++g_drv.invalid_path_calls;
        g_drv.last_error = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    if (!g_drv.driver_loaded) {
        g_drv.last_error = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    if (!g_drv.access_allowed) {
        g_drv.last_error = ERROR_ACCESS_DENIED;
        return INVALID_HANDLE_VALUE;
    }
    g_drv.handle_open = 1;
    if (g_drv.stale_pending_on_open) {
        g_drv.pending = 1;
        g_drv.seq = 77u;
    }
    g_drv.last_error = ERROR_SUCCESS;
    return (HANDLE)(intptr_t)0x7001;
}

BOOL CloseHandle(HANDLE h) {
    if (h != (HANDLE)(intptr_t)0x7001 || !g_drv.handle_open) {
        g_drv.last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    ++g_drv.close_calls;
    g_drv.handle_open = 0;
    g_drv.pending = 0;
    g_drv.current_loaded = 0;
    g_drv.last_error = ERROR_SUCCESS;
    return TRUE;
}

BOOL DeviceIoControl(HANDLE h, DWORD code, LPVOID in_buf, DWORD in_len,
                     LPVOID out_buf, DWORD out_len, LPDWORD returned, LPVOID ov) {
    GXP_WIFI_REQ req;
    (void)ov;
    if (returned) *returned = 0u;

    if (h != (HANDLE)(intptr_t)0x7001 || !g_drv.handle_open) {
        g_drv.last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    if (code != GXP_IOCTL_WIFI) {
        g_drv.last_error = ERROR_INVALID_FUNCTION;
        return FALSE;
    }
    if (!g_drv.g9wb_available) {
        g_drv.last_error = ERROR_NOT_SUPPORTED;
        return FALSE;
    }
    if (g_drv.other_owner_active) {
        g_drv.last_error = ERROR_SHARING_VIOLATION;
        return FALSE;
    }
    if (!in_buf || in_len != sizeof(GXP_WIFI_REQ) || !out_buf || !returned) {
        ++g_drv.abi_violations;
        g_drv.last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }

    memcpy(&req, in_buf, sizeof(req));
    if (req.version != GXP_WIFI_ABI_VERSION ||
        req.size != sizeof(GXP_WIFI_REQ) ||
        req.reserved != 0u) {
        ++g_drv.abi_violations;
        g_drv.last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }

    if (req.cmd == GXP_WIFI_CMD_PROBE) {
        GXP_WIFI_BASIC_REPLY rep;
        ++g_drv.probe_calls;
        if (req.op != 0u || req.x != 0u || req.y != 0u || req.text_len != 0u ||
            !drv_bytes_zero(req.text, 0u, GXP_WIFI_TEXT_CAP) ||
            out_len < sizeof(rep)) {
            ++g_drv.abi_violations;
            g_drv.last_error = ERROR_INVALID_PARAMETER;
            return FALSE;
        }
        memset(&rep, 0, sizeof(rep));
        rep.version = GXP_WIFI_ABI_VERSION;
        rep.size = sizeof(rep);
        rep.pending = g_drv.pending ? 1u : 0u;
        memcpy(out_buf, &rep, sizeof(rep));
        *returned = sizeof(rep);
        g_drv.last_error = ERROR_SUCCESS;
        return TRUE;
    }

    if (req.cmd == GXP_WIFI_CMD_CANCEL) {
        GXP_WIFI_BASIC_REPLY rep;
        ++g_drv.cancel_calls;
        if (req.op != 0u || req.x != 0u || req.y != 0u || req.text_len != 0u ||
            !drv_bytes_zero(req.text, 0u, GXP_WIFI_TEXT_CAP) ||
            out_len < sizeof(rep)) {
            ++g_drv.abi_violations;
            g_drv.last_error = ERROR_INVALID_PARAMETER;
            return FALSE;
        }
        g_drv.pending = 0;
        g_drv.current_loaded = 0;
        g_drv.stale_pending_on_open = 0;
        memset(&rep, 0, sizeof(rep));
        rep.version = GXP_WIFI_ABI_VERSION;
        rep.size = sizeof(rep);
        rep.pending = 0u;
        memcpy(out_buf, &rep, sizeof(rep));
        *returned = sizeof(rep);
        g_drv.last_error = ERROR_SUCCESS;
        return TRUE;
    }

    if (req.cmd == GXP_WIFI_CMD_SEND) {
        GXP_WIFI_SEND_REPLY rep;
        if (out_len < sizeof(rep)) {
            ++g_drv.abi_violations;
            g_drv.last_error = ERROR_INSUFFICIENT_BUFFER;
            return FALSE;
        }
        if (g_drv.force_send_fail_err != 0) {
            g_drv.last_error = (DWORD)g_drv.force_send_fail_err;
            return FALSE;
        }
        if (g_drv.pending) {
            g_drv.last_error = ERROR_BUSY;
            return FALSE;
        }
        if (req.op < GXP_WIFI_OP_SCAN || req.op > GXP_WIFI_OP_DISCONNECT) {
            ++g_drv.abi_violations;
            g_drv.last_error = ERROR_INVALID_PARAMETER;
            return FALSE;
        }
        if (req.op != GXP_WIFI_OP_JOIN) {
            if (req.x != 0u || req.y != 0u || req.text_len != 0u ||
                !drv_bytes_zero(req.text, 0u, GXP_WIFI_TEXT_CAP)) {
                ++g_drv.abi_violations;
                g_drv.last_error = ERROR_INVALID_PARAMETER;
                return FALSE;
            }
        } else {
            if (req.y == 0u || req.x >= GXP_WIFI_MAX_ROW_INDEX ||
                (req.text_len != 0u &&
                 (req.text_len < GXP_WIFI_MIN_PASS_LEN || req.text_len > GXP_WIFI_MAX_PASS_LEN)) ||
                !drv_bytes_zero(req.text, req.text_len, GXP_WIFI_TEXT_CAP)) {
                ++g_drv.abi_violations;
                g_drv.last_error = ERROR_INVALID_PARAMETER;
                return FALSE;
            }
            g_drv.last_join_x = (int)req.x;
            g_drv.last_join_y = (int)req.y;
            memset(g_drv.last_join_pass, 0, sizeof(g_drv.last_join_pass));
            if (req.text_len > 0u) {
                memcpy(g_drv.last_join_pass, req.text, req.text_len);
            }
        }

        if (req.op == GXP_WIFI_OP_SCAN) ++g_drv.scan_sends;
        else if (req.op == GXP_WIFI_OP_STATUS) ++g_drv.status_sends;
        else if (req.op == GXP_WIFI_OP_JOIN) ++g_drv.join_sends;
        else if (req.op == GXP_WIFI_OP_DISCONNECT) ++g_drv.disconnect_sends;

        if (++g_drv.seq == 0u) ++g_drv.seq;
        g_drv.pending = 1;
        g_drv.active_op = req.op;
        if (g_drv.q_head < g_drv.q_count) {
            g_drv.current = g_drv.queue[g_drv.q_head++];
            g_drv.current_loaded = 1;
        } else {
            memset(&g_drv.current, 0, sizeof(g_drv.current));
            g_drv.current.pending_polls = 100000;
            g_drv.current_loaded = 1;
        }

        memset(&rep, 0, sizeof(rep));
        rep.version = GXP_WIFI_ABI_VERSION;
        rep.size = sizeof(rep);
        rep.seq = g_drv.force_bad_send_seq ? 0u : g_drv.seq;
        memcpy(out_buf, &rep, sizeof(rep));
        *returned = sizeof(rep);
        g_drv.last_error = ERROR_SUCCESS;
        return TRUE;
    }

    if (req.cmd == GXP_WIFI_CMD_POLL) {
        GXP_WIFI_POLL_REPLY *rep = (GXP_WIFI_POLL_REPLY *)out_buf;
        if (req.op != 0u || req.x != 0u || req.y != 0u || req.text_len != 0u ||
            !drv_bytes_zero(req.text, 0u, GXP_WIFI_TEXT_CAP) ||
            out_len < sizeof(GXP_WIFI_POLL_REPLY)) {
            ++g_drv.abi_violations;
            g_drv.last_error = ERROR_INVALID_PARAMETER;
            return FALSE;
        }
        if (!g_drv.pending || !g_drv.current_loaded) {
            g_drv.last_error = ERROR_INVALID_FUNCTION;
            return FALSE;
        }
        if (g_drv.current.pending_polls > 0) {
            --g_drv.current.pending_polls;
            memset(&rep->hdr, 0, sizeof(rep->hdr));
            rep->hdr.version = GXP_WIFI_ABI_VERSION;
            rep->hdr.size = g_drv.current.corrupt_size ? 12u : sizeof(GXP_WIFI_POLL_HEADER);
            rep->hdr.kind = GXP_WIFI_POLL_PENDING;
            rep->hdr.seq = g_drv.seq;
            *returned = sizeof(GXP_WIFI_POLL_HEADER);
            g_drv.last_error = ERROR_SUCCESS;
            return TRUE;
        }

        g_drv.pending = 0;
        g_drv.current_loaded = 0;
        memset(rep, 0, sizeof(*rep));
        rep->hdr.version = GXP_WIFI_ABI_VERSION;
        rep->hdr.size = g_drv.current.corrupt_size ? 100u : sizeof(GXP_WIFI_POLL_REPLY);
        rep->hdr.kind = g_drv.current.corrupt_kind ? 9u : g_drv.current.kind;
        rep->hdr.seq = g_drv.current.corrupt_seq ? (g_drv.seq ^ 1u) : g_drv.seq;
        if (g_drv.current.fill_unterminated) {
            memset(rep->generation, '7', sizeof(rep->generation));
            memset(rep->status, 'S', sizeof(rep->status));
            memset(rep->networks, 'N', sizeof(rep->networks));
        } else {
            strncpy(rep->generation, g_drv.current.gen, sizeof(rep->generation) - 1);
            strncpy(rep->status, g_drv.current.status, sizeof(rep->status) - 1);
            strncpy(rep->networks, g_drv.current.networks, sizeof(rep->networks) - 1);
        }
        *returned = sizeof(GXP_WIFI_POLL_REPLY);
        g_drv.last_error = ERROR_SUCCESS;
        return TRUE;
    }

    ++g_drv.abi_violations;
    g_drv.last_error = ERROR_INVALID_PARAMETER;
    return FALSE;
}

DWORD GetLastError(void) { return g_drv.last_error; }
DWORD GetTickCount(void) { return g_drv.tick_ms; }
int lstrlenA(LPCSTR s) { return s ? (int)strlen(s) : 0; }

/* -------------------------------------------------------------------------- */
/* Simulated Heap (with wipe check) + Simulated IPHLPAPI                      */
/* -------------------------------------------------------------------------- */

typedef struct {
    void *ptr;
    size_t size;
    int in_use;
} TrackedAlloc;

static TrackedAlloc g_allocs[64];
static int g_heap_unwiped_frees = 0;
static int g_heap_active = 0;

HANDLE GetProcessHeap(void) { return (HANDLE)(intptr_t)0x9001; }

LPVOID HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes) {
    void *p;
    int i;
    (void)hHeap;
    if (dwBytes == 0) return NULL;
    p = (dwFlags & HEAP_ZERO_MEMORY) ? calloc(1, dwBytes) : malloc(dwBytes);
    if (!p) return NULL;
    for (i = 0; i < 64; ++i) {
        if (!g_allocs[i].in_use) {
            g_allocs[i].ptr = p;
            g_allocs[i].size = dwBytes;
            g_allocs[i].in_use = 1;
            ++g_heap_active;
            break;
        }
    }
    return p;
}

BOOL HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem) {
    int i;
    (void)hHeap; (void)dwFlags;
    if (!lpMem) return TRUE;
    for (i = 0; i < 64; ++i) {
        if (g_allocs[i].in_use && g_allocs[i].ptr == lpMem) {
            const unsigned char *b = (const unsigned char *)lpMem;
            size_t k;
            for (k = 0; k < g_allocs[i].size; ++k) {
                if (b[k] != 0u) {
                    ++g_heap_unwiped_frees;
                    break;
                }
            }
            g_allocs[i].in_use = 0;
            g_allocs[i].ptr = NULL;
            g_allocs[i].size = 0;
            --g_heap_active;
            break;
        }
    }
    free(lpMem);
    return TRUE;
}

typedef struct {
    DWORD index;
    UINT type;
    UINT dhcp_enabled;
    char guid[64];
    char desc[64];
    char ip[16];
    char mask[16];
    char gw[16];
    char dhcp_srv[16];
    char dns[16];
    int64_t lease_obtained;
    int64_t lease_expires;
    DWORD admin_status;
    DWORD oper_status;
    int if_entry_fail;
} SimAdapter;

static struct {
    int api_fail;
    int overflow_retries_left;
    int count;
    SimAdapter adapters[8];
} g_net;

static void net_reset(void) {
    memset(&g_net, 0, sizeof(g_net));
}

static void net_add_adapter(DWORD index, UINT type, UINT dhcp_enabled,
                            const char *ip, const char *gw, const char *dhcp_srv,
                            const char *dns, int64_t lease_obt, int64_t lease_exp,
                            DWORD oper_status) {
    SimAdapter *a;
    if (g_net.count >= 8) return;
    a = &g_net.adapters[g_net.count++];
    memset(a, 0, sizeof(*a));
    a->index = index;
    a->type = type;
    a->dhcp_enabled = dhcp_enabled;
    snprintf(a->guid, sizeof(a->guid), "{DEAD%04u-BEEF-4000-8000-112233445566}", (unsigned)index);
    snprintf(a->desc, sizeof(a->desc), "Synthetic-NIC-%u", (unsigned)index);
    if (ip) strncpy(a->ip, ip, sizeof(a->ip) - 1);
    strncpy(a->mask, "255.255.255.0", sizeof(a->mask) - 1);
    if (gw) strncpy(a->gw, gw, sizeof(a->gw) - 1);
    if (dhcp_srv) strncpy(a->dhcp_srv, dhcp_srv, sizeof(a->dhcp_srv) - 1);
    if (dns) strncpy(a->dns, dns, sizeof(a->dns) - 1);
    a->lease_obtained = lease_obt;
    a->lease_expires = lease_exp;
    a->admin_status = 1u;
    a->oper_status = oper_status;
}

ULONG GetAdaptersInfo(PIP_ADAPTER_INFO AdapterInfo, PULONG SizePointer) {
    ULONG needed;
    int i;
    if (!SizePointer) return ERROR_INVALID_PARAMETER;
    if (g_net.api_fail) return ERROR_NOT_SUPPORTED;
    if (g_net.count == 0) {
        *SizePointer = 0u;
        return ERROR_NO_DATA;
    }
    needed = (ULONG)(g_net.count * (int)sizeof(IP_ADAPTER_INFO));
    if (!AdapterInfo || *SizePointer < needed) {
        *SizePointer = needed;
        return ERROR_BUFFER_OVERFLOW;
    }
    if (g_net.overflow_retries_left > 0) {
        --g_net.overflow_retries_left;
        *SizePointer = needed + (ULONG)sizeof(IP_ADAPTER_INFO);
        return ERROR_BUFFER_OVERFLOW;
    }
    memset(AdapterInfo, 0, needed);
    for (i = 0; i < g_net.count; ++i) {
        IP_ADAPTER_INFO *dst = &AdapterInfo[i];
        const SimAdapter *src = &g_net.adapters[i];
        dst->Next = (i + 1 < g_net.count) ? &AdapterInfo[i + 1] : NULL;
        dst->Index = src->index;
        dst->Type = src->type;
        dst->DhcpEnabled = src->dhcp_enabled;
        dst->AddressLength = 6u;
        dst->Address[0] = 0x02u;
        dst->Address[1] = 0xAAu;
        dst->Address[2] = 0xBBu;
        dst->Address[3] = 0xCCu;
        dst->Address[4] = 0xDDu;
        dst->Address[5] = (BYTE)src->index;
        strncpy(dst->AdapterName, src->guid, sizeof(dst->AdapterName) - 1);
        strncpy(dst->Description, src->desc, sizeof(dst->Description) - 1);
        strncpy(dst->IpAddressList.IpAddress.String, src->ip, sizeof(dst->IpAddressList.IpAddress.String) - 1);
        strncpy(dst->IpAddressList.IpMask.String, src->mask, sizeof(dst->IpAddressList.IpMask.String) - 1);
        strncpy(dst->GatewayList.IpAddress.String, src->gw, sizeof(dst->GatewayList.IpAddress.String) - 1);
        strncpy(dst->DhcpServer.IpAddress.String, src->dhcp_srv, sizeof(dst->DhcpServer.IpAddress.String) - 1);
        dst->LeaseObtained = src->lease_obtained;
        dst->LeaseExpires = src->lease_expires;
    }
    return ERROR_SUCCESS;
}

DWORD GetIfEntry(PMIB_IFROW pIfRow) {
    int i;
    if (!pIfRow) return ERROR_INVALID_PARAMETER;
    for (i = 0; i < g_net.count; ++i) {
        if (g_net.adapters[i].index == pIfRow->dwIndex) {
            if (g_net.adapters[i].if_entry_fail) return ERROR_INVALID_FUNCTION;
            pIfRow->dwType = g_net.adapters[i].type;
            pIfRow->dwAdminStatus = g_net.adapters[i].admin_status;
            pIfRow->dwOperStatus = g_net.adapters[i].oper_status;
            return NO_ERROR;
        }
    }
    return ERROR_INVALID_PARAMETER;
}

DWORD GetPerAdapterInfo(ULONG IfIndex, PIP_PER_ADAPTER_INFO pPerAdapterInfo, PULONG pOutBufLen) {
    int i;
    if (!pOutBufLen) return ERROR_INVALID_PARAMETER;
    for (i = 0; i < g_net.count; ++i) {
        if (g_net.adapters[i].index == IfIndex) {
            if (!pPerAdapterInfo || *pOutBufLen < sizeof(IP_PER_ADAPTER_INFO)) {
                *pOutBufLen = (ULONG)sizeof(IP_PER_ADAPTER_INFO);
                return ERROR_BUFFER_OVERFLOW;
            }
            memset(pPerAdapterInfo, 0, sizeof(*pPerAdapterInfo));
            strncpy(pPerAdapterInfo->DnsServerList.IpAddress.String,
                    g_net.adapters[i].dns,
                    sizeof(pPerAdapterInfo->DnsServerList.IpAddress.String) - 1);
            return ERROR_SUCCESS;
        }
    }
    return ERROR_INVALID_PARAMETER;
}

/* -------------------------------------------------------------------------- */
/* CLI hook harness                                                           */
/* -------------------------------------------------------------------------- */

static char g_cli_out[4096];
static size_t g_cli_out_len = 0;
static int g_cli_fail_emit = 0;

static void cli_out_reset(void) {
    memset(g_cli_out, 0, sizeof(g_cli_out));
    g_cli_out_len = 0;
    g_cli_fail_emit = 0;
}

static unsigned int sim_now_ms(void) { return (unsigned int)g_drv.tick_ms; }
static void sim_sleep_ms(unsigned int ms) { g_drv.tick_ms += ms; }

static int sim_emit(const char *s) {
    size_t n;
    if (g_cli_fail_emit) return 0;
    if (!s) return 1;
    n = strlen(s);
    if (g_cli_out_len + n >= sizeof(g_cli_out)) return 0;
    memcpy(g_cli_out + g_cli_out_len, s, n);
    g_cli_out_len += n;
    g_cli_out[g_cli_out_len] = '\0';
    return 1;
}

static G7CliHooks make_cli_hooks(void) {
    G7CliHooks h;
    h.now_ms = sim_now_ms;
    h.sleep_ms = sim_sleep_ms;
    h.emit = sim_emit;
    h.bridge_open = bridge_open;
    h.bridge_send = bridge_send;
    h.bridge_poll = bridge_poll;
    h.bridge_cancel = bridge_cancel;
    h.bridge_close = bridge_close;
    h.bridge_last_error = bridge_last_error;
    h.dhcp_query = dhcp_query_status;
    return h;
}

/* -------------------------------------------------------------------------- */
/* Scenario 1: Ring-3 Bridge Client (B1-B8)                                   */
/* -------------------------------------------------------------------------- */

static void test_scenario_bridge(void) {
    char gen[2048], st[256], nets[4096];
    int r;
    ++g_scenarios;

    /* Missing driver */
    drv_reset();
    g_drv.driver_loaded = 0;
    CHECK("B3", bridge_open() == 0 && bridge_last_error() == BRIDGE_ERR_NO_DRIVER,
          "NO_DRIVER mapped cleanly");
    CHECK("B2", g_drv.invalid_path_calls == 0, "Bridge always opens \\\\.\\Glass7");
    CHECK("B2", strcmp(bridge_error_message(BRIDGE_ERR_NO_DRIVER),
                       "Glass7 bridge driver (\\\\.\\Glass7) is not available.") == 0,
          "Bridge error message references Glass7 device path");

    /* Access denied (UAC non-admin) */
    drv_reset();
    g_drv.access_allowed = 0;
    CHECK("B3", bridge_open() == 0 && bridge_last_error() == BRIDGE_ERR_ACCESS_DENIED,
          "ACCESS_DENIED mapped cleanly");

    /* Single-owner in-use contention releases handle */
    drv_reset();
    g_drv.other_owner_active = 1;
    CHECK("B3", bridge_open() == 0 && bridge_last_error() == BRIDGE_ERR_IN_USE && !g_drv.handle_open,
          "IN_USE closes handle without holding slot");

    /* G9WB unavailable */
    drv_reset();
    g_drv.g9wb_available = 0;
    CHECK("B3", bridge_open() == 0 && bridge_last_error() == BRIDGE_ERR_UNAVAILABLE && !g_drv.handle_open,
          "UNAVAILABLE closes handle");

    /* Stale pending op on probe triggers CMD_CANCEL */
    drv_reset();
    g_drv.stale_pending_on_open = 1;
    CHECK("B4", bridge_open() == 1 && g_drv.cancel_calls == 1 && !g_drv.pending,
          "Stale pending cleared via CMD_CANCEL on open");

    /* Wrap-safe 35s timeout across 0xFFFFFFFF -> 0x0000xxxx triggers CMD_CANCEL */
    g_drv.tick_ms = 0xFFFFF000u;
    drv_clear_replies();
    drv_push_reply(100, GXP_WIFI_POLL_STATUS, "", "disconnected", "");
    CHECK("B7", bridge_send(WIFI_OP_STATUS, 0, 0, "") == 1, "Send status before tick wrap");
    g_drv.tick_ms = 0xFFFFF000u + 34999u;
    CHECK("B7", bridge_poll(gen, st, nets) == BRIDGE_POLL_PENDING, "Still pending at 34999ms across wrap");
    g_drv.tick_ms = 0xFFFFF000u + 35001u;
    CHECK("B4", bridge_poll(gen, st, nets) == BRIDGE_POLL_ERR_TIMEOUT && g_drv.cancel_calls == 2,
          "35s timeout cancels kernel op cleanly across wrap");

    /* Corrupt sequence and unterminated reply handling */
    drv_clear_replies();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "ok", "");
    g_drv.queue[0].corrupt_seq = 1;
    CHECK("B5", bridge_send(WIFI_OP_STATUS, 0, 0, "") == 1, "Send for corrupt seq");
    CHECK("B5", bridge_poll(gen, st, nets) == BRIDGE_POLL_ERR_IO, "Corrupt seq rejected");

    drv_clear_replies();
    drv_push_reply(0, GXP_WIFI_POLL_LIST, "", "", "");
    g_drv.queue[0].fill_unterminated = 1;
    CHECK("B5", bridge_send(WIFI_OP_SCAN, 0, 0, "") == 1, "Send for unterminated strings");
    r = bridge_poll(gen, st, nets);
    CHECK("B5", r == BRIDGE_POLL_LIST && gen[2047] == '\0' && st[255] == '\0' && nets[4095] == '\0',
          "Unterminated reply forced NUL-terminated");

    /* Passphrase validation & bridge_send(OP_JOIN) + bridge_cancel() */
    CHECK("B6", bridge_send(WIFI_OP_SCAN, 0, 0, "12345678") == 0, "Reject passphrase on OP_SCAN");
    CHECK("B6", bridge_send(WIFI_OP_JOIN, 0, 1, "short7!") == 0, "Reject 7-char passphrase");
    CHECK("B6", bridge_send(WIFI_OP_JOIN, 0, 1, "bad\x01pass") == 0, "Reject control char in passphrase");
    drv_clear_replies();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -52dBm SynthLab", "");
    CHECK("B6", bridge_send(WIFI_OP_JOIN, 2, 7, "SyntheticPass123!") == 1 &&
                g_drv.last_join_x == 2 && g_drv.last_join_y == 7 &&
                strcmp(g_drv.last_join_pass, "SyntheticPass123!") == 0,
          "Valid WPA2 passphrase forwarded cleanly via GXP_IOCTL_WIFI");
    CHECK("B6", bridge_poll(gen, st, nets) == BRIDGE_POLL_STATUS, "Join reply polled cleanly");
    drv_clear_replies();
    drv_push_reply(5, GXP_WIFI_POLL_STATUS, "", "connected OPEN -60dBm OpenLab", "");
    CHECK("B4", bridge_send(WIFI_OP_JOIN, 0, 7, "") == 1 && bridge_cancel() == 1 && !g_drv.pending,
          "bridge_cancel() aborts in-flight op cleanly");

    /* bridge_close() while pending cancels op and NEVER sends OP_DISCONNECT */
    drv_clear_replies();
    drv_push_reply(10, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -55dBm SynthNet", "");
    CHECK("B8", bridge_send(WIFI_OP_STATUS, 0, 0, "") == 1, "Pending op before close");
    bridge_close();
    CHECK("B8", g_drv.disconnect_sends == 0 && !g_drv.handle_open && g_drv.abi_violations == 0,
          "bridge_close never sends OP_DISCONNECT and has zero ABI violations");
}

/* -------------------------------------------------------------------------- */
/* Scenario 2: Wi-Fi State Machine & Security Invariants (L1-L6)              */
/* -------------------------------------------------------------------------- */

static void test_scenario_wifi_logic(void) {
    WifiController c;
    WifiAction act;
    WifiParsedStatus ps;
    ++g_scenarios;

    /* Signal bar thresholds */
    CHECK("L1", wifi_calc_bars(-50) == 4 && wifi_calc_bars(-55) == 4 &&
                wifi_calc_bars(-56) == 3 && wifi_calc_bars(-67) == 3 &&
                wifi_calc_bars(-68) == 2 && wifi_calc_bars(-75) == 2 &&
                wifi_calc_bars(-76) == 1 && wifi_calc_bars(-127) == 1 &&
                wifi_calc_bars(0) == WIFI_LEVEL_UNKNOWN &&
                wifi_calc_bars(-128) == WIFI_LEVEL_UNKNOWN,
          "Signal bar dBm thresholds match expected radio curve");

    /* Left-to-right parsing: SSID containing -50dBm not misinterpreted as RSSI */
    wifi_parse_status("connected WPA2 Fake -50dBm SSID", &ps);
    CHECK("L1", ps.kind == WIFI_ST_CONNECTED && ps.sec == WIFI_SEC_WPA2 &&
                ps.has_rssi == 0 && strcmp(ps.ssid, "Fake -50dBm SSID") == 0,
          "SSID containing -50dBm never misparsed as RSSI");

    wifi_parse_status("connected WPA3 -61dBm KeychainNet", &ps);
    CHECK("L5", ps.kind == WIFI_ST_CONNECTED && ps.sec == WIFI_SEC_WPA3 &&
                ps.has_rssi == 1 && ps.rssi_dbm == -61 && strcmp(ps.ssid, "KeychainNet") == 0,
          "Firmware Keychain WPA3 autojoin parsed cleanly");

    /* Connected WPA2 state preserved across failed scan (zero auto-retry) */
    wifi_ctrl_init(&c, 1, NULL, 1000u, &act);
    CHECK("L5", act.kind == WIFI_ACT_SEND_OP && act.op == WIFI_OP_STATUS, "Startup sends OP_STATUS");
    wifi_ctrl_on_send_result(&c, &act, 1, 1000u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "connected WPA2 -58dBm SynthLab", "", 1100u, &act);
    CHECK("L5", c.phase == WIFI_PHASE_CONNECTED && c.conn_valid == 1 && c.tray_bars == 3 &&
                act.kind == WIFI_ACT_SEND_OP && act.op == WIFI_OP_SCAN,
          "Connected WPA2 triggers single startup scan");
    wifi_ctrl_on_send_result(&c, &act, 1, 1100u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "scan while associated unsupported", "", 1200u, &act);
    CHECK("L5", c.conn_valid == 1 && c.phase == WIFI_PHASE_CONNECTED &&
                c.scan_retry_pending == 0 && strstr(c.status_text, "Connected to SynthLab") != NULL,
          "Failed scan while connected preserves link and disables retries");

    /* WPA2 temp drop -> assisted recovery only; never downgrades to OPEN evil twin */
    wifi_ctrl_on_tick(&c, 10000u, 0, 0, &act);
    CHECK("L3", act.kind == WIFI_ACT_SEND_OP && act.op == WIFI_OP_STATUS, "Periodic status poll");
    wifi_ctrl_on_send_result(&c, &act, 1, 10000u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "disconnected: link lost", "", 10100u, &act);
    CHECK("L3", c.recov_mode == WIFI_RECOV_ASSISTED && c.recov_wait_pending == 1,
          "WPA2 drop enters assisted recovery (never auto-join)");
    wifi_ctrl_on_tick(&c, 13200u, 0, 0, &act);
    CHECK("L3", act.kind == WIFI_ACT_SEND_OP && act.op == WIFI_OP_SCAN, "Assisted recovery scan");
    wifi_ctrl_on_send_result(&c, &act, 1, 13200u);
    /* Only an OPEN evil twin is visible -> must NOT match WPA2 target */
    wifi_ctrl_on_reply(&c, WIFI_POLL_LIST, "5", "ok", "OPEN\t-45\tSynthLab\n", 13300u, &act);
    CHECK("L3", act.kind == WIFI_ACT_NONE && c.recov_target_visible == 0,
          "WPA2 recovery refuses OPEN evil twin downgrade");
    /* Now real WPA2 target reappears -> prompts user, NEVER auto-joins */
    wifi_ctrl_on_tick(&c, 22000u, 0, 0, &act);
    wifi_ctrl_on_send_result(&c, &act, 1, 22000u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_LIST, "6", "ok", "WPA2\t-54\tSynthLab\n", 22100u, &act);
    CHECK("L3", act.kind == WIFI_ACT_NONE && c.recov_target_visible == 1 &&
                strstr(c.status_text, "re-enter passphrase") != NULL,
          "WPA2 recovery never auto-joins and never stores credentials");

    /* Security drop (MIC error / BSSID changed) blocks all recovery fail-closed */
    wifi_ctrl_init(&c, 1, NULL, 1000u, &act);
    wifi_ctrl_on_send_result(&c, &act, 1, 1000u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "connected WPA2 -52dBm SecureNet", "", 1100u, &act);
    c.startup_scan_pending = 0;
    c.active_op = WIFI_OP_STATUS;
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "disconnected: mic error", "", 1200u, &act);
    CHECK("L4", c.recov_mode == WIFI_RECOV_NONE && c.recov_security_blocked == 1 &&
                act.kind == WIFI_ACT_NONE,
          "Security disconnect blocks recovery fail-closed");

    /* Intentional disconnect blocks recovery */
    wifi_ctrl_init(&c, 1, NULL, 1000u, &act);
    wifi_ctrl_on_send_result(&c, &act, 1, 1000u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "connected OPEN -60dBm GuestOpen", "", 1100u, &act);
    wifi_ctrl_on_send_result(&c, &act, 1, 1100u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_LIST, "2", "ok", "OPEN\t-60\tGuestOpen\n", 1200u, &act);
    wifi_ctrl_user_disconnect(&c, 1300u, &act);
    CHECK("L4", act.kind == WIFI_ACT_SEND_OP && act.op == WIFI_OP_DISCONNECT, "User disconnect sent");
    wifi_ctrl_on_send_result(&c, &act, 1, 1300u);
    wifi_ctrl_on_reply(&c, WIFI_POLL_STATUS, "", "disconnected", "", 1400u, &act);
    CHECK("L4", c.user_disconnected == 1 && c.recov_mode == WIFI_RECOV_NONE,
          "Intentional disconnect blocks auto-recovery");
}

/* -------------------------------------------------------------------------- */
/* Scenario 3: Read-Only DHCP Status Inspector (D1-D7)                        */
/* -------------------------------------------------------------------------- */

static void test_scenario_dhcp(void) {
    G7DhcpSummary s;
    char gui[160];
    ++g_scenarios;

    /* Active DHCP lease on Ethernet + ignore loopback & Vista/7 tunnels */
    net_reset();
    g_net.overflow_retries_left = 1;
    net_add_adapter(1u, MIB_IF_TYPE_LOOPBACK, 0u, "127.0.0.1", "0.0.0.0", "0.0.0.0", "", 0, 0, IF_OPER_STATUS_OPERATIONAL);
    net_add_adapter(2u, IF_TYPE_TUNNEL, 0u, "10.0.0.2", "0.0.0.0", "0.0.0.0", "", 0, 0, IF_OPER_STATUS_OPERATIONAL);
    net_add_adapter(3u, MIB_IF_TYPE_ETHERNET, 1u, "192.168.77.42", "192.168.77.1", "192.168.77.254", "192.168.77.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_OPERATIONAL);
    dhcp_query_status(&s);
    dhcp_format_gui_text(&s, gui, (int)sizeof(gui));
    CHECK("D2", s.api_ok == 1 && s.adapter_count == 1 && s.link_up_count == 1,
          "Loopback and NT 6.x tunnels excluded from adapter count");
    CHECK("D6", s.verdict == G7_DHCP_LEASED && s.dhcp_leased_count == 1 &&
                s.gateway_count == 1 && s.dns_count == 1,
          "Active DHCP lease + gateway + DNS detected");
    CHECK("D1", strstr(gui, "192.168") == NULL && strstr(gui, "DEAD") == NULL &&
                strstr(gui, "Active lease") != NULL,
          "GUI DHCP text contains zero addresses/GUIDs");

    /* APIPA fallback (169.254.x.x) never reported as LEASED */
    net_reset();
    net_add_adapter(4u, MIB_IF_TYPE_ETHERNET, 1u, "169.254.12.34", "0.0.0.0", "0.0.0.0", "",
                    0, 0, IF_OPER_STATUS_OPERATIONAL);
    dhcp_query_status(&s);
    CHECK("D3", s.verdict == G7_DHCP_APIPA && s.apipa_count == 1 && s.dhcp_leased_count == 0,
          "APIPA 169.254.x.x classified as APIPA, not LEASED");

    /* Disconnected Ethernet with stale IPv4 -> LINK_DOWN, not LEASED */
    net_reset();
    net_add_adapter(5u, MIB_IF_TYPE_ETHERNET, 1u, "192.168.77.99", "192.168.77.1", "192.168.77.1", "192.168.77.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_DISCONNECTED);
    dhcp_query_status(&s);
    CHECK("D4", s.verdict == G7_DHCP_LINK_DOWN && s.adapter_count == 1 &&
                s.link_up_count == 0 && s.dhcp_leased_count == 0,
          "Disconnected adapter with stale IP classified as LINK_DOWN");

    /* Static IPv4 */
    net_reset();
    net_add_adapter(6u, IF_TYPE_IEEE80211, 0u, "10.20.30.40", "10.20.30.1", "0.0.0.0", "10.20.30.1",
                    0, 0, IF_OPER_STATUS_OPERATIONAL);
    dhcp_query_status(&s);
    CHECK("D6", s.verdict == G7_DHCP_STATIC && s.static_count == 1 && s.dhcp_leased_count == 0,
          "Static IPv4 classified as STATIC");

    /* Operational Ethernet waiting for DHCP (0.0.0.0) */
    net_reset();
    net_add_adapter(7u, MIB_IF_TYPE_ETHERNET, 1u, "0.0.0.0", "0.0.0.0", "0.0.0.0", "",
                    0, 0, IF_OPER_STATUS_OPERATIONAL);
    dhcp_query_status(&s);
    CHECK("D5", s.verdict == G7_DHCP_NO_LEASE && s.link_up_count == 1,
          "0.0.0.0 operational adapter classified as NO_LEASE");

    /* Alternate static fallback while DhcpEnabled=1 (no DHCP server, no lease window) */
    net_reset();
    net_add_adapter(8u, MIB_IF_TYPE_ETHERNET, 1u, "10.0.50.5", "10.0.50.1", "0.0.0.0", "10.0.50.1",
                    0, 0, IF_OPER_STATUS_OPERATIONAL);
    dhcp_query_status(&s);
    CHECK("D6", s.verdict == G7_DHCP_STATIC && s.static_count == 1 && s.dhcp_leased_count == 0,
          "DHCP-enabled adapter with alternate static config classified as STATIC");

    /* GetIfEntry failure falls back cleanly when IPv4 is configured */
    net_reset();
    net_add_adapter(9u, MIB_IF_TYPE_ETHERNET, 1u, "192.168.50.5", "192.168.50.1", "192.168.50.1", "192.168.50.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_OPERATIONAL);
    g_net.adapters[0].if_entry_fail = 1;
    dhcp_query_status(&s);
    CHECK("D4", s.verdict == G7_DHCP_LEASED && s.dhcp_leased_count == 1,
          "GetIfEntry failure falls back gracefully for active configured IPv4");

    /* No adapters (ERROR_NO_DATA) and API failure */
    net_reset();
    dhcp_query_status(&s);
    CHECK("D5", s.api_ok == 1 && s.verdict == G7_DHCP_NO_ADAPTER, "ERROR_NO_DATA -> NO_ADAPTER");

    net_reset();
    g_net.api_fail = 1;
    dhcp_query_status(&s);
    CHECK("D5", s.api_ok == 0 && s.verdict == G7_DHCP_UNAVAILABLE, "API error -> UNAVAILABLE");

    /* Heap scrub & leak check */
    CHECK("D1", g_heap_unwiped_frees == 0 && g_heap_active == 0,
          "All temporary IP_ADAPTER_INFO / IP_PER_ADAPTER_INFO buffers wiped before HeapFree");
}

/* -------------------------------------------------------------------------- */
/* Scenario 4: CLI Argument Parser (C6)                                       */
/* -------------------------------------------------------------------------- */

static void test_scenario_cmdline(void) {
    ++g_scenarios;
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE") == G7_CMD_NORMAL, "No args -> NORMAL");
    CHECK("C6", g7wifi_parse_cmdline("\"C:\\Program Files\\Glass7\\G7WIFI.EXE\" /status") == G7_CMD_STATUS,
          "Quoted path + /status -> STATUS");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE -SCAN") == G7_CMD_SCAN, "-SCAN -> SCAN");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE /tray") == G7_CMD_TRAY, "/tray -> TRAY");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE /traytest") == G7_CMD_TRAYTEST, "/traytest -> TRAYTEST");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE -radiotest") == G7_CMD_RADIOTEST, "-radiotest -> RADIOTEST");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE /status /scan") == G7_CMD_INVALID, "Conflicting flags rejected");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE /scan extra") == G7_CMD_INVALID, "Extra token rejected");
    CHECK("C6", g7wifi_parse_cmdline("G7WIFI.EXE /bogus") == G7_CMD_INVALID, "Unknown flag rejected");
}

/* -------------------------------------------------------------------------- */
/* Scenario 5: Bounded Noninteractive /status (C1-C5)                         */
/* -------------------------------------------------------------------------- */

static void test_scenario_cli_status(void) {
    G7CliHooks h = make_cli_hooks();
    int rc;
    ++g_scenarios;

    /* Connected WPA2 (Keychain autojoin) + DHCP LEASED -> exit 0, zero private strings */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(1, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -54dBm PrivateHomeSSID_42", "");
    net_add_adapter(1u, MIB_IF_TYPE_ETHERNET, 1u, "192.168.88.15", "192.168.88.1", "192.168.88.2", "192.168.88.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_OPERATIONAL);
    rc = g7cli_run_status(&h);
    CHECK("C1", rc == G7_CLI_OK, "/status connected+leased returns 0");
    CHECK("C1", strstr(g_cli_out, "G7WIFI_MODE=STATUS\r\n") != NULL &&
                strstr(g_cli_out, "BRIDGE_STATE=OK\r\n") != NULL &&
                strstr(g_cli_out, "WIFI_CONNECTED=1\r\n") != NULL &&
                strstr(g_cli_out, "WIFI_SECURITY=WPA2\r\n") != NULL &&
                strstr(g_cli_out, "WIFI_BARS=4\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_VERDICT=LEASED\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_GATEWAY=1\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_DNS=1\r\n") != NULL,
          "/status emits expected privacy-safe verdicts");
    CHECK("C1", strstr(g_cli_out, "PrivateHomeSSID") == NULL &&
                strstr(g_cli_out, "192.168") == NULL &&
                strstr(g_cli_out, "DEAD") == NULL &&
                strstr(g_cli_out, "Synthetic-NIC") == NULL,
          "/status NEVER emits SSID, IP, GUID, or adapter description");
    CHECK("C3", g_drv.join_sends == 0 && g_drv.disconnect_sends == 0 &&
                g_drv.scan_sends == 0 && !g_drv.handle_open,
          "/status never mutates radio and closes handle");

    /* Connected WPA3 + DHCP APIPA -> exit 1 */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "scanning", "");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA3 -68dBm SecretCorpWPA3", "");
    net_add_adapter(2u, MIB_IF_TYPE_ETHERNET, 1u, "169.254.99.8", "0.0.0.0", "0.0.0.0", "",
                    0, 0, IF_OPER_STATUS_OPERATIONAL);
    rc = g7cli_run_status(&h);
    CHECK("C2", rc == G7_CLI_CONNECTED_NO_DHCP &&
                strstr(g_cli_out, "WIFI_SECURITY=WPA3\r\n") != NULL &&
                strstr(g_cli_out, "WIFI_BARS=2\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_VERDICT=APIPA\r\n") != NULL &&
                strstr(g_cli_out, "SecretCorpWPA3") == NULL &&
                strstr(g_cli_out, "169.254") == NULL,
          "/status settles brief scanning, reports WPA3 + APIPA, zero leaks");

    /* Bridge ACCESS_DENIED still reports DHCP status */
    drv_reset();
    net_reset();
    cli_out_reset();
    g_drv.access_allowed = 0;
    net_add_adapter(3u, MIB_IF_TYPE_ETHERNET, 1u, "10.1.2.3", "10.1.2.1", "10.1.2.1", "10.1.2.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_OPERATIONAL);
    rc = g7cli_run_status(&h);
    CHECK("C1", rc == G7_CLI_ERR_BRIDGE_ACCESS_DENIED &&
                strstr(g_cli_out, "BRIDGE_STATE=ACCESS_DENIED\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_VERDICT=LEASED\r\n") != NULL &&
                strstr(g_cli_out, "10.1.2") == NULL,
          "/status reports ACCESS_DENIED and read-only DHCP without leaking IP");

    /* Bounded timeout (unresponsive firmware stops at 15s deadline) */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(10000, GXP_WIFI_POLL_STATUS, "", "never", "");
    rc = g7cli_run_status(&h);
    CHECK("C2", rc == G7_CLI_STATUS_TIMEOUT &&
                (g_drv.tick_ms - 1000u) <= 15500u &&
                g_drv.cancel_calls == 1 && !g_drv.handle_open,
          "/status enforces 15s hard timeout and cancels pending op");

    /* Stdout write error -> exit 18 */
    drv_reset();
    net_reset();
    cli_out_reset();
    g_cli_fail_emit = 1;
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "disconnected", "");
    rc = g7cli_run_status(&h);
    CHECK("C5", rc == G7_CLI_ERR_OUTPUT, "/status returns 18 on stdout write failure");
}

/* -------------------------------------------------------------------------- */
/* Scenario 6: Bounded Noninteractive /scan (C1-C5)                           */
/* -------------------------------------------------------------------------- */

static void test_scenario_cli_scan(void) {
    G7CliHooks h = make_cli_hooks();
    int rc;
    ++g_scenarios;

    /* Connected WPA2 + mixed scan (with OPEN evil twin) + DHCP LEASED -> exit 0, zero SSIDs */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -59dBm TopSecretHome", "");
    drv_push_reply(2, GXP_WIFI_POLL_LIST, "12", "ok",
                   "OPEN\t-40\tTopSecretHome\n"
                   "WPA2\t-59\tTopSecretHome\n"
                   "WPA3\t-63\tNeighborWPA3\n"
                   "OTHER\t-70\tLegacyWEP\n"
                   "WPA2\t-72\tCafeNet\n");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -58dBm TopSecretHome", "");
    net_add_adapter(1u, MIB_IF_TYPE_ETHERNET, 1u, "172.16.4.10", "172.16.4.1", "172.16.4.1", "172.16.4.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_OPERATIONAL);
    rc = g7cli_run_scan(&h);
    CHECK("C1", rc == G7_CLI_OK, "/scan connected happy path returns 0");
    CHECK("C1", strstr(g_cli_out, "G7WIFI_MODE=SCAN\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_RESULT=OK\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_GEN=12\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_TOTAL=5\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_WPA2=2\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_OPEN=1\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_WPA3=1\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_OTHER=1\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_CONNECTED_SEEN=1\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_LINK_PRESERVED=1\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_VERDICT=LEASED\r\n") != NULL,
          "/scan reports accurate counts, connected-seen, link-preserved, and DHCP verdict");
    CHECK("C1", strstr(g_cli_out, "TopSecretHome") == NULL &&
                strstr(g_cli_out, "NeighborWPA3") == NULL &&
                strstr(g_cli_out, "LegacyWEP") == NULL &&
                strstr(g_cli_out, "CafeNet") == NULL &&
                strstr(g_cli_out, "172.16") == NULL,
          "/scan NEVER leaks any SSID or IP address");
    CHECK("C3", g_drv.join_sends == 0 && g_drv.disconnect_sends == 0 && !g_drv.handle_open,
          "/scan sends zero JOIN/DISCONNECT and closes bridge");

    /* Scan while associated unsupported -> exit 40, link preserved */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -55dBm KeepAliveNet", "");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "scan while associated unsupported", "");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -55dBm KeepAliveNet", "");
    rc = g7cli_run_scan(&h);
    CHECK("C4", rc == G7_CLI_SCAN_ASSOC_UNSUPPORTED &&
                strstr(g_cli_out, "SCAN_RESULT=ASSOC_UNSUPPORTED\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_LINK_PRESERVED=1\r\n") != NULL &&
                strstr(g_cli_out, "KeepAliveNet") == NULL,
          "/scan maps scan-while-associated-unsupported cleanly to exit 40");

    /* Scan disrupted active connection -> exit 46 */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -55dBm DroppedNet", "");
    drv_push_reply(0, GXP_WIFI_POLL_LIST, "3", "ok", "WPA2\t-55\tDroppedNet\n");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "disconnected: link lost", "");
    rc = g7cli_run_scan(&h);
    CHECK("C4", rc == G7_CLI_SCAN_DISRUPTED &&
                strstr(g_cli_out, "SCAN_LINK_PRESERVED=0\r\n") != NULL &&
                strstr(g_cli_out, "DroppedNet") == NULL,
          "/scan detects link disruption and returns 46");

    /* Disconnected scan with invalid generation -> exit 48 */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "disconnected", "");
    drv_push_reply(0, GXP_WIFI_POLL_LIST, "0", "ok", "WPA2\t-60\tSomeNet\n");
    rc = g7cli_run_scan(&h);
    CHECK("C1", rc == G7_CLI_SCAN_INVALID_GEN &&
                strstr(g_cli_out, "SCAN_RESULT=INVALID_GEN\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_LINK_PRESERVED=NA\r\n") != NULL &&
                strstr(g_cli_out, "SomeNet") == NULL,
          "/scan rejects invalid generation 0 with exit 48");

    /* Partial scan (scan timeout with valid gen & rows) -> exit 0, SCAN_RESULT=PARTIAL */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "disconnected", "");
    drv_push_reply(0, GXP_WIFI_POLL_LIST, "14", "scan timeout (partial)", "WPA2\t-65\tPartialSSID\n");
    rc = g7cli_run_scan(&h);
    CHECK("C1", rc == G7_CLI_OK &&
                strstr(g_cli_out, "SCAN_RESULT=PARTIAL\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_TOTAL=1\r\n") != NULL &&
                strstr(g_cli_out, "PartialSSID") == NULL,
          "/scan reports PARTIAL cleanly with zero SSID leak");

    /* Connected scan timeout cancels pending scan and still checks post-scan link */
    drv_reset();
    net_reset();
    cli_out_reset();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -55dBm StableNet", "");
    drv_push_reply(100000, GXP_WIFI_POLL_LIST, "15", "ok", "");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -55dBm StableNet", "");
    rc = g7cli_run_scan(&h);
    CHECK("C2", rc == G7_CLI_SCAN_BRIDGE_ERROR &&
                strstr(g_cli_out, "SCAN_RESULT=BRIDGE_ERROR\r\n") != NULL &&
                strstr(g_cli_out, "SCAN_LINK_PRESERVED=1\r\n") != NULL &&
                strstr(g_cli_out, "StableNet") == NULL &&
                g_drv.cancel_calls >= 1 && !g_drv.handle_open,
          "/scan bounds scan timeout, cancels kernel op, verifies link preserved");

    /* Bridge unavailable on /scan still emits DHCP verdict */
    drv_reset();
    net_reset();
    cli_out_reset();
    g_drv.g9wb_available = 0;
    net_add_adapter(1u, MIB_IF_TYPE_ETHERNET, 1u, "10.9.8.7", "10.9.8.1", "10.9.8.1", "10.9.8.1",
                    1700000000LL, 1700086400LL, IF_OPER_STATUS_OPERATIONAL);
    rc = g7cli_run_scan(&h);
    CHECK("C1", rc == G7_CLI_ERR_BRIDGE_UNAVAILABLE &&
                strstr(g_cli_out, "BRIDGE_STATE=UNAVAILABLE\r\n") != NULL &&
                strstr(g_cli_out, "DHCP_VERDICT=LEASED\r\n") != NULL &&
                strstr(g_cli_out, "10.9.8") == NULL,
          "/scan reports UNAVAILABLE and DHCP verdict without IP leak");
}

/* -------------------------------------------------------------------------- */
/* Scenario 7: Supervised /radiotest E2E (R1)                                 */
/* -------------------------------------------------------------------------- */

static struct {
    WifiController ctrl;
    int alive;
    int visible;
    int iconic;
    int destroyed;
    int activated;
    int tray_present;
    int tray_level;
    int tray_dbm;
    int tray_adds;
    int tray_mods;
    int tray_del_ok;
    int has_icon[WIFI_LEVEL_UNKNOWN + 1];
    char tray_tip[64];
    int last_poll_res;
    char last_scan_status[256];
    int selected_row;
    int mutations;
    int saw_quit;
} g_rt;

static void rt_reset_state(void) {
    memset(&g_rt, 0, sizeof(g_rt));
    g_rt.tray_level = -1;
    g_rt.selected_row = -1;
}

static void rt_sync_tray(void) {
    int lvl = wifi_ctrl_tray_level(&g_rt.ctrl);
    const char *custom = wifi_ctrl_tray_tip(&g_rt.ctrl);
    if (lvl < 0 || lvl > WIFI_LEVEL_UNKNOWN) lvl = WIFI_LEVEL_UNKNOWN;
    g_rt.has_icon[lvl] = 1;
    g_rt.tray_level = lvl;
    g_rt.tray_dbm = g_rt.ctrl.tray_dbm;
    if (custom && custom[0]) {
        strncpy(g_rt.tray_tip, custom, sizeof(g_rt.tray_tip) - 1);
    } else if (lvl == WIFI_LEVEL_OFF) {
        strcpy(g_rt.tray_tip, "Wi-Fi - Not connected");
    } else if (lvl == WIFI_LEVEL_UNKNOWN) {
        strcpy(g_rt.tray_tip, "Wi-Fi - Signal unavailable");
    } else {
        snprintf(g_rt.tray_tip, sizeof(g_rt.tray_tip),
                 "Wi-Fi - Connected (%d/4 bars, %d dBm)", lvl, g_rt.tray_dbm);
    }
    if (g_rt.tray_present) ++g_rt.tray_mods;
    else { g_rt.tray_present = 1; ++g_rt.tray_adds; }
}

static void rt_pump_once_sim(int *saw_quit) {
    if (g_rt.ctrl.active_op != WIFI_OP_NONE) {
        char gen[2048], st[256], nets[4096];
        int r = bridge_poll(gen, st, nets);
        if (r != BRIDGE_POLL_PENDING) {
            WifiAction act;
            g_rt.last_poll_res = r;
            if (g_rt.ctrl.active_op == WIFI_OP_SCAN) {
                wifi_sanitize_text(st, g_rt.last_scan_status, (int)sizeof(g_rt.last_scan_status));
            }
            wifi_ctrl_on_reply(&g_rt.ctrl, r, gen, st, nets, (unsigned int)g_drv.tick_ms, &act);
            if (act.kind != WIFI_ACT_NONE) {
                if (act.op == WIFI_OP_JOIN || act.op == WIFI_OP_DISCONNECT) {
                    ++g_rt.mutations;
                }
            }
            rt_sync_tray();
        }
    }
    if (saw_quit && g_rt.saw_quit) *saw_quit = 1;
}

static int rt_check_exp(void) { return G7_RADIOTEST_OK; }
static int rt_create(void) { g_rt.alive = 1; g_rt.visible = 0; return G7_RADIOTEST_OK; }
static int rt_true(void) { return 1; }
static int rt_alive(void) { return g_rt.alive; }
static int rt_visible(void) { return g_rt.visible; }
static int rt_iconic(void) { return g_rt.iconic; }
static void rt_tstart(void) {
    g_rt.has_icon[WIFI_LEVEL_UNKNOWN] = 1;
    g_rt.tray_present = 1;
    g_rt.tray_adds = 1;
    g_rt.tray_level = WIFI_LEVEL_UNKNOWN;
    strcpy(g_rt.tray_tip, "Wi-Fi - Signal unavailable");
}
static int rt_tpresent(void) { return g_rt.tray_present; }
static int rt_thas(int l) { return (l >= 0 && l <= WIFI_LEVEL_UNKNOWN) ? g_rt.has_icon[l] : 0; }
static int rt_tmatch(int l) { return (g_rt.tray_present && g_rt.tray_level == l) ? 1 : 0; }
static int rt_tlevel(void) { return g_rt.tray_present ? g_rt.tray_level : -1; }
static int rt_tdbm(void) { return g_rt.tray_present ? g_rt.tray_dbm : 0; }
static int rt_tadds(void) { return g_rt.tray_adds; }
static int rt_tmods(void) { return g_rt.tray_mods; }
static int rt_tavail(void) { if (!g_rt.tray_present) return 0; ++g_rt.tray_mods; return 1; }
static int rt_tdelok(void) { return g_rt.tray_del_ok; }
static void rt_ttip(char *b, int cap) { strncpy(b, g_rt.tray_tip, (size_t)(cap - 1)); b[cap - 1] = '\0'; }
static void rt_tstop(void) { g_rt.tray_del_ok = g_rt.tray_present ? 1 : 0; g_rt.tray_present = 0; }
static int rt_tprobe(void) { return 0; }

static int rt_init_st(void) {
    WifiAction act;
    wifi_ctrl_init(&g_rt.ctrl, 1, NULL, (unsigned int)g_drv.tick_ms, &act);
    g_rt.ctrl.startup_scan_pending = 0;
    g_rt.ctrl.status_timer_armed = 0;
    if (bridge_send(act.op, 0, 0, "")) {
        wifi_ctrl_on_send_result(&g_rt.ctrl, &act, 1, (unsigned int)g_drv.tick_ms);
        return 1;
    }
    return 0;
}

static int rt_st(void) {
    WifiAction act;
    memset(&act, 0, sizeof(act));
    act.kind = WIFI_ACT_SEND_OP;
    act.op = WIFI_OP_STATUS;
    act.is_auto = 1;
    if (bridge_send(WIFI_OP_STATUS, 0, 0, "")) {
        wifi_ctrl_on_send_result(&g_rt.ctrl, &act, 1, (unsigned int)g_drv.tick_ms);
        return 1;
    }
    return 0;
}

static int rt_sc(void) {
    WifiAction act;
    wifi_ctrl_user_refresh(&g_rt.ctrl, 0, NULL, (unsigned int)g_drv.tick_ms, &act);
    g_rt.ctrl.manual_scan_retry_armed = 0;
    if (act.kind == WIFI_ACT_SEND_OP && bridge_send(WIFI_OP_SCAN, 0, 0, "")) {
        wifi_ctrl_on_send_result(&g_rt.ctrl, &act, 1, (unsigned int)g_drv.tick_ms);
        return 1;
    }
    return 0;
}

static int rt_aop(void) { return g_rt.ctrl.active_op; }
static int rt_lpr(void) { return g_rt.last_poll_res; }
static void rt_lss(char *b, int cap) { strncpy(b, g_rt.last_scan_status, (size_t)(cap - 1)); b[cap - 1] = '\0'; }
static const WifiController *rt_cptr(void) { return &g_rt.ctrl; }
static int rt_act_post(void) { g_rt.activated = 1; g_rt.visible = 1; return 1; }
static int rt_act_get(void) { return g_rt.activated; }
static void rt_act_rst(void) { g_rt.activated = 0; }
static void rt_rep(void) {}
static int rt_lcnt(void) { return g_rt.ctrl.net_count; }
static int rt_sel(int idx, const char *ssid) {
    if (idx < 0 || idx >= g_rt.ctrl.net_count) return 0;
    if (strcmp(g_rt.ctrl.nets[idx].ssid, ssid) != 0) return 0;
    g_rt.selected_row = idx;
    return 1;
}
static int rt_post_ui(int idx) { return g_rt.selected_row == idx; }
static int rt_muts(void) { return g_rt.mutations; }
static void rt_close(void) { g_rt.visible = 0; }
static void rt_destroy(void) { g_rt.alive = 0; g_rt.visible = 0; g_rt.destroyed = 1; g_rt.saw_quit = 1; rt_tstop(); bridge_close(); }
static int rt_dest(void) { return g_rt.destroyed; }

static RadioTestHooks make_rt_hooks(void) {
    RadioTestHooks h;
    h.now_ms = sim_now_ms; h.sleep_ms = sim_sleep_ms; h.pump_once = rt_pump_once_sim;
    h.check_explorer = rt_check_exp; h.create_picker = rt_create;
    h.verify_controls_created = rt_true; h.verify_controls_visible = rt_true;
    h.is_window_alive = rt_alive; h.is_window_visible = rt_visible;
    h.is_window_iconic = rt_iconic; h.verify_picker_geometry = rt_true;
    h.tray_start = rt_tstart; h.tray_is_present = rt_tpresent;
    h.tray_has_icon = rt_thas; h.tray_icon_matches = rt_tmatch;
    h.tray_current_level = rt_tlevel; h.tray_current_dbm = rt_tdbm;
    h.tray_add_count = rt_tadds; h.tray_modify_count = rt_tmods;
    h.tray_available = rt_tavail; h.tray_last_delete_ok = rt_tdelok;
    h.tray_current_tip = rt_ttip; h.tray_stop = rt_tstop;
    h.tray_probe_after_delete = rt_tprobe;
    h.bridge_open = bridge_open; h.bridge_last_error = bridge_last_error;
    h.bridge_close = bridge_close; h.start_initial_status = rt_init_st;
    h.start_status = rt_st; h.start_scan = rt_sc;
    h.active_op = rt_aop; h.last_poll_res = rt_lpr;
    h.get_last_scan_status = rt_lss; h.ctrl = rt_cptr;
    h.wifi_bars_for_dbm = wifi_calc_bars;
    h.post_tray_activate = rt_act_post; h.icon_activated = rt_act_get;
    h.reset_icon_activated = rt_act_rst; h.repaint_picker = rt_rep;
    h.verify_pre_scan_ui = rt_true; h.list_count = rt_lcnt;
    h.select_list_row = rt_sel; h.verify_post_select_ui = rt_post_ui;
    h.mutation_attempts = rt_muts; h.click_close = rt_close;
    h.destroy_picker = rt_destroy; h.window_destroyed = rt_dest;
    return h;
}

static void test_scenario_radiotest(void) {
    RadioTestHooks h = make_rt_hooks();
    int rc;
    ++g_scenarios;

    /* Happy path: selects ONLY exact authenticated WPA2 row (ignores OPEN evil twin) */
    drv_reset();
    rt_reset_state();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -56dBm LabAuthNet", "");
    drv_push_reply(1, GXP_WIFI_POLL_LIST, "9", "ok",
                   "OPEN\t-45\tLabAuthNet\n"
                   "WPA2\t-56\tLabAuthNet\n");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -54dBm LabAuthNet", "");
    rc = radiotest_run(&h);
    CHECK("R1", rc == G7_RADIOTEST_OK && g_rt.selected_row == 1 &&
                g_drv.join_sends == 0 && g_drv.disconnect_sends == 0 &&
                !g_drv.handle_open,
          "/radiotest selects only exact authenticated row with zero mutations");

    /* OPEN evil twin only -> exit 51 */
    drv_reset();
    rt_reset_state();
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -56dBm LabAuthNet", "");
    drv_push_reply(0, GXP_WIFI_POLL_LIST, "10", "ok", "OPEN\t-45\tLabAuthNet\n");
    drv_push_reply(0, GXP_WIFI_POLL_STATUS, "", "connected WPA2 -56dBm LabAuthNet", "");
    rc = radiotest_run(&h);
    CHECK("R1", rc == G7_RADIOTEST_ERR_CURRENT_NET_NOT_IN_LIST,
          "/radiotest rejects OPEN evil twin with exit 51");
}

int main(int argc, char **argv) {
    const char *report_path = NULL;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
            report_path = argv[++i];
        }
    }

    test_scenario_bridge();
    test_scenario_wifi_logic();
    test_scenario_dhcp();
    test_scenario_cmdline();
    test_scenario_cli_status();
    test_scenario_cli_scan();
    test_scenario_radiotest();

    if (report_path) {
        FILE *f = fopen(report_path, "wb");
        if (!f) {
            fprintf(stderr, "ERROR: Cannot write report %s\n", report_path);
            return 2;
        }
        fprintf(f,
                "{\n"
                "  \"suite\": \"glass7-wifi-host-e2e\",\n"
                "  \"scope\": \"HOST_EMULATION_ONLY_NO_LIVE_RADIO_OR_HARDWARE\",\n"
                "  \"abi\": {\n"
                "    \"device_path\": \"\\\\\\\\.\\\\Glass7\",\n"
                "    \"ioctl_wifi\": \"0x%08x\",\n"
                "    \"req_size\": %u,\n"
                "    \"basic_reply_size\": %u,\n"
                "    \"send_reply_size\": %u,\n"
                "    \"poll_header_size\": %u,\n"
                "    \"poll_reply_size\": %u\n"
                "  },\n"
                "  \"scenarios\": %d,\n"
                "  \"checks\": %d,\n"
                "  \"failures\": %d,\n"
                "  \"heap_unwiped_frees\": %d,\n"
                "  \"status\": \"%s\"\n"
                "}\n",
                (unsigned int)GXP_IOCTL_WIFI,
                (unsigned int)sizeof(GXP_WIFI_REQ),
                (unsigned int)sizeof(GXP_WIFI_BASIC_REPLY),
                (unsigned int)sizeof(GXP_WIFI_SEND_REPLY),
                (unsigned int)sizeof(GXP_WIFI_POLL_HEADER),
                (unsigned int)sizeof(GXP_WIFI_POLL_REPLY),
                g_scenarios, g_checks, g_failures, g_heap_unwiped_frees,
                g_failures == 0 ? "PASS" : "FAIL");
        fclose(f);
    }

    printf("Glass7 Wi-Fi Host E2E: %d scenarios, %d checks, %d failures (%s)\n",
           g_scenarios, g_checks, g_failures, g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
