/*
 * Host-emulated end-to-end verification harness for the Glass7 AMD64 NT 6.0-6.3
 * unified kernel bridge.
 *
 * Compiles and exercises the VERBATIM production modules together:
 *   ctl.c (G7CTL.EXE) -> simulated Win32 SCM/FS/DeviceIoControl ->
 *   bridge.c (G7.SYS DriverEntry / dispatch / unload) ->
 *   wifi_kernel.c (G9WB 0x5040..0x504C) & panel_kernel.c (DXP1 0x50D0..0x50DC)
 *   + AuroraCsm ROM window (0x000FD000..0x000FEFFF).
 *
 * Covers every failure mode in FAILURE_MODES.md using synthetic test inputs only.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include <ddk/ntifs.h>
#include <windows.h>
#include "../../include/gxp.h"
#include "../../include/gxp_boards.h"
#include "../../include/gxp_os.h"
#include "wifi_abi.h"
#include "wifi_kernel.h"
#include "panel_abi.h"
#include "panel_kernel.h"

extern NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry);
extern int g7ctl_run(int argc, WCHAR **argv);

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
/* Simulated Kernel Environment + AuroraCsm BIOS ROM (0xFD000..0xFEFFF)       */
/* -------------------------------------------------------------------------- */

static struct {
    /* OS version returned by kernel RtlGetVersion */
    ULONG    os_major;
    ULONG    os_minor;
    ULONG    os_build;
    USHORT   os_sp_major;
    UCHAR    os_product_type;
    NTSTATUS rtl_ver_status;

    /* Kernel runtime state */
    KIRQL    irql;
    BOOLEAN  is_admin;
    BOOLEAN  null_token;
    int      fail_mm_map;
    NTSTATUS fail_create_dev;
    NTSTATUS fail_create_link;

    /* Resource balance & tracking */
    int      mm_map_calls;
    int      mm_unmap_calls;
    int      mm_mapped;
    int      dev_create_calls;
    int      dev_delete_calls;
    int      dev_alive;
    int      link_create_calls;
    int      link_delete_calls;
    int      link_alive;

    /* AuroraCsm 8 KiB BIOS ROM window (0xFD000..0xFEFFF) */
    uint8_t  rom[0x2000];
    int      smc_tear_countdown;
    int      tp_tear_countdown;

    /* Driver & active device */
    DRIVER_OBJECT driver;
    DEVICE_OBJECT dev_obj;
    uint8_t       dev_ext[512];
    int           driver_loaded;
} g_kern;

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t rd32_u8(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void rom_populate_board(uint32_t chip, uint32_t board, uint32_t caps,
                               uint32_t fw_flags, int with_wifi_bios) {
    static const char banner[] = "Aurora CSM Legacy BIOS v1.0";
    memset(g_kern.rom, 0, sizeof(g_kern.rom));
    memcpy(g_kern.rom + 0x1000, banner, sizeof(banner));

    /* GXP1 descriptor at 0x0080 (0xFD080) */
    uint32_t fields[8] = {
        0x31505847u, /* "GXP1" */
        GXP_VERSION,
        32u,
        chip,
        board,
        caps,
        fw_flags,
        0u
    };
    uint32_t sum = 0;
    for (int i = 0; i < 7; ++i) sum += fields[i];
    fields[7] = (uint32_t)(0u - sum);
    for (int i = 0; i < 8; ++i) wr32(g_kern.rom + 0x0080 + 4 * i, fields[i]);

    /* G9WB BIOS magic at 0x0070 (0xFD070) */
    if (with_wifi_bios) wr32(g_kern.rom + 0x0070, 0x42573947u);

    /* Valid G9SM SMC record at 0x0000 (0xFD000) */
    wr32(g_kern.rom + 0x0000, 0x4d533947u); /* "G9SM" */
    wr32(g_kern.rom + 0x0004, 0x03ff2001u); /* ver=1, size=32, all 10 valid flags */
    wr32(g_kern.rom + 0x0008, 42u);         /* even nonzero seq */
    wr32(g_kern.rom + 0x000c, 0x00550001u); /* sample battery/ac payload */
    wr32(g_kern.rom + 0x0010, 0x0190012cu); /* sample thermal payload */
    wr32(g_kern.rom + 0x0014, 0x07d007d0u); /* sample fan payload */
    wr32(g_kern.rom + 0x0018, 0x00000001u);
    wr32(g_kern.rom + 0x001c, 0u);          /* reserved == 0 */

    /* Valid G9TP trackpad record at 0x0040 (0xFD040) */
    wr32(g_kern.rom + 0x0040, 0x50543947u); /* "G9TP" */
    wr32(g_kern.rom + 0x0044, 0x00011001u); /* ver=1, size=16, bit 16 set */
    wr32(g_kern.rom + 0x0048, 7u);          /* counter */
    wr32(g_kern.rom + 0x004c, 0u);          /* reserved == 0 */
}

static void rom_populate_valid_j516c(uint32_t caps, int with_wifi_bios) {
    rom_populate_board(0x6031u, 0x0046u, caps, 0u, with_wifi_bios);
}

static void kern_reset_defaults(void) {
    memset(&g_kern, 0, sizeof(g_kern));
    g_kern.os_major = 6u;
    g_kern.os_minor = 1u;
    g_kern.os_build = 7601u;
    g_kern.os_sp_major = 1u;
    g_kern.os_product_type = VER_NT_WORKSTATION;
    g_kern.rtl_ver_status = STATUS_SUCCESS;
    g_kern.irql = PASSIVE_LEVEL;
    g_kern.is_admin = TRUE;
    g_kern.null_token = FALSE;
    rom_populate_valid_j516c(GXP_CAP_SMC | GXP_CAP_TRACKPAD | GXP_CAP_WIFI | GXP_CAP_GPU, 1);
}

/* Kernel API hooks used by verbatim bridge.c / panel_kernel.c */
KIRQL g7_test_KeGetCurrentIrql(VOID) {
    return g_kern.irql;
}

NTSTATUS g7_test_RtlGetVersion(PRTL_OSVERSIONINFOW info) {
    if (g_kern.rtl_ver_status != STATUS_SUCCESS) return g_kern.rtl_ver_status;
    PRTL_OSVERSIONINFOEXW ex = (PRTL_OSVERSIONINFOEXW)info;
    ex->dwMajorVersion = g_kern.os_major;
    ex->dwMinorVersion = g_kern.os_minor;
    ex->dwBuildNumber = g_kern.os_build;
    ex->dwPlatformId = VER_PLATFORM_WIN32_NT;
    if (ex->dwOSVersionInfoSize >= sizeof(RTL_OSVERSIONINFOEXW)) {
        ex->wServicePackMajor = g_kern.os_sp_major;
        ex->wServicePackMinor = 0u;
        ex->wProductType = g_kern.os_product_type;
    }
    return STATUS_SUCCESS;
}

PVOID g7_test_MmMapIoSpace(PHYSICAL_ADDRESS addr, size_t bytes, MEMORY_CACHING_TYPE cache) {
    (void)cache;
    g_kern.mm_map_calls++;
    if (g_kern.fail_mm_map || addr.QuadPart != 0x000fd000LL || bytes != 0x2000u)
        return NULL;
    g_kern.mm_mapped = 1;
    return g_kern.rom;
}

VOID g7_test_MmUnmapIoSpace(PVOID base, size_t bytes) {
    if (base == g_kern.rom && bytes == 0x2000u) {
        g_kern.mm_unmap_calls++;
        g_kern.mm_mapped = 0;
    }
}

NTSTATUS g7_test_IoCreateDevice(PDRIVER_OBJECT drv, ULONG ext_sz, PUNICODE_STRING name,
                                ULONG dev_type, ULONG dev_chars, BOOLEAN excl,
                                PDEVICE_OBJECT *out_dev) {
    (void)name;
    (void)dev_type;
    (void)excl;
    g_kern.dev_create_calls++;
    if (g_kern.fail_create_dev != STATUS_SUCCESS) return g_kern.fail_create_dev;
    if (ext_sz > sizeof(g_kern.dev_ext) || !(dev_chars & FILE_DEVICE_SECURE_OPEN))
        return STATUS_INVALID_PARAMETER;
    memset(&g_kern.dev_obj, 0, sizeof(g_kern.dev_obj));
    memset(g_kern.dev_ext, 0xA5, sizeof(g_kern.dev_ext));
    g_kern.dev_obj.DriverObject = drv;
    g_kern.dev_obj.DeviceExtension = g_kern.dev_ext;
    g_kern.dev_obj.Flags = DO_DEVICE_INITIALIZING;
    drv->DeviceObject = &g_kern.dev_obj;
    *out_dev = &g_kern.dev_obj;
    g_kern.dev_alive = 1;
    return STATUS_SUCCESS;
}

VOID g7_test_IoDeleteDevice(PDEVICE_OBJECT dev) {
    if (dev == &g_kern.dev_obj) {
        g_kern.dev_delete_calls++;
        g_kern.dev_alive = 0;
        if (dev->DriverObject) dev->DriverObject->DeviceObject = NULL;
    }
}

NTSTATUS g7_test_IoCreateSymbolicLink(PUNICODE_STRING link, PUNICODE_STRING target) {
    (void)link;
    (void)target;
    g_kern.link_create_calls++;
    if (g_kern.fail_create_link != STATUS_SUCCESS) return g_kern.fail_create_link;
    g_kern.link_alive = 1;
    return STATUS_SUCCESS;
}

NTSTATUS g7_test_IoDeleteSymbolicLink(PUNICODE_STRING link) {
    (void)link;
    g_kern.link_delete_calls++;
    g_kern.link_alive = 0;
    return STATUS_SUCCESS;
}

VOID g7_test_KeInitializeMutex(PKMUTEX m, ULONG level) {
    (void)level;
    m->initialized = 1;
    m->held = 0;
    m->acquires = 0;
    m->releases = 0;
}

NTSTATUS g7_test_KeWaitForSingleObject(PVOID obj, KWAIT_REASON reason,
                                       KPROCESSOR_MODE mode, BOOLEAN alertable,
                                       PLARGE_INTEGER timeout) {
    (void)reason; (void)mode; (void)alertable; (void)timeout;
    PKMUTEX m = (PKMUTEX)obj;
    m->held = 1;
    m->acquires++;
    return STATUS_SUCCESS;
}

LONG g7_test_KeReleaseMutex(PKMUTEX m, BOOLEAN wait) {
    (void)wait;
    m->held = 0;
    m->releases++;
    return 0;
}

VOID g7_test_IoCompleteRequest(PIRP irp, CCHAR boost) {
    (void)boost;
    irp->completed = 1;
}

static int g_fake_token_sentinel = 1;

VOID g7_test_SeCaptureSubjectContext(PSECURITY_SUBJECT_CONTEXT ctx) {
    ctx->captured = 1;
    ctx->PrimaryToken = g_kern.null_token ? NULL : (PACCESS_TOKEN)&g_fake_token_sentinel;
}

PACCESS_TOKEN g7_test_SeQuerySubjectContextToken(PSECURITY_SUBJECT_CONTEXT ctx) {
    return ctx->PrimaryToken;
}

BOOLEAN g7_test_SeTokenIsAdmin(PACCESS_TOKEN tok) {
    if (tok == NULL) {
        fprintf(stderr, "FATAL: SeTokenIsAdmin called with NULL token!\n");
        abort();
    }
    return g_kern.is_admin;
}

VOID g7_test_SeReleaseSubjectContext(PSECURITY_SUBJECT_CONTEXT ctx) {
    ctx->captured = 0;
    ctx->PrimaryToken = NULL;
}

/* -------------------------------------------------------------------------- */
/* Faithful G9WB Wi-Fi Port Emulator (0x5040..0x504C)                         */
/* -------------------------------------------------------------------------- */

static struct {
    int      present;
    uint32_t seq;
    uint32_t filling;
    uint32_t active;
    uint32_t req_words[21];
    uint32_t req_pos;
    uint32_t pending_polls;
    uint32_t reply_pos;
    uint32_t reply_ready;
    uint8_t  reply_data[GXP_WIFI_G9WB_HEAD];

    /* Fault injection */
    int      force_bad_seq;      /* 1 -> 0, 2 -> 0xFFFFFFFF */
    int      corrupt_reply_len;
    int      corrupt_reply_meta;

    /* Audit counters */
    int      port_writes;
    int      aborts;
    int      sends;
    int      disconnect_sends;
    int      bad_port_access;
    uint32_t last_op;
    uint32_t last_x;
    uint32_t last_y;
    char     last_text[65];

    /* Next scripted reply */
    uint32_t next_kind;
    char     next_gen[64];
    char     next_status[128];
    char     next_networks[256];
} g_wifi_hw;

static void wifi_hw_reset(int present) {
    memset(&g_wifi_hw, 0, sizeof(g_wifi_hw));
    g_wifi_hw.present = present;
    g_wifi_hw.seq = 10u;
    g_wifi_hw.next_kind = GXP_WIFI_POLL_LIST;
    strcpy(g_wifi_hw.next_gen, "1");
    strcpy(g_wifi_hw.next_status, "ok");
    strcpy(g_wifi_hw.next_networks, "WPA2\t-48\tLabTestNet\n");
}

static void wifi_hw_build_reply(uint32_t seq) {
    memset(g_wifi_hw.reply_data, 0, sizeof(g_wifi_hw.reply_data));
    uint32_t magic = g_wifi_hw.corrupt_reply_meta ? 0xDEADBEEFu : GXP_WIFI_G9WB_MAGIC;
    wr32(g_wifi_hw.reply_data + 0, magic);
    wr32(g_wifi_hw.reply_data + 4, seq);
    wr32(g_wifi_hw.reply_data + 8, g_wifi_hw.next_kind);
    memcpy(g_wifi_hw.reply_data + 32, g_wifi_hw.next_gen, strlen(g_wifi_hw.next_gen));
    memcpy(g_wifi_hw.reply_data + 32 + GXP_WIFI_GEN_CAP, g_wifi_hw.next_status, strlen(g_wifi_hw.next_status));
    memcpy(g_wifi_hw.reply_data + 32 + GXP_WIFI_GEN_CAP + GXP_WIFI_STATUS_CAP,
           g_wifi_hw.next_networks, strlen(g_wifi_hw.next_networks));
    g_wifi_hw.reply_pos = 0;
    g_wifi_hw.reply_ready = 1;
}

ULONG gxp_wifi_test_in32(USHORT port) {
    if (port < 0x5040u || port > 0x504Cu || (port & 3u) != 0u) {
        g_wifi_hw.bad_port_access++;
        return 0xFFFFFFFFu;
    }
    if (!g_wifi_hw.present) return 0xFFFFFFFFu;
    if (port == 0x5040u) return GXP_WIFI_G9WB_MAGIC;
    if (port == 0x5044u) {
        if (g_wifi_hw.force_bad_seq == 1) return 0u;
        if (g_wifi_hw.force_bad_seq == 2) return 0xFFFFFFFFu;
        g_wifi_hw.seq++;
        return g_wifi_hw.seq;
    }
    if (port == 0x5048u) {
        if (!g_wifi_hw.active) return 0u;
        if (g_wifi_hw.pending_polls > 0u) {
            g_wifi_hw.pending_polls--;
            return 0u;
        }
        g_wifi_hw.active = 0u;
        if (g_wifi_hw.corrupt_reply_len) return 1234u;
        wifi_hw_build_reply(g_wifi_hw.seq);
        return GXP_WIFI_G9WB_HEAD;
    }
    if (port == 0x504Cu) {
        if (!g_wifi_hw.reply_ready || g_wifi_hw.reply_pos + 4u > GXP_WIFI_G9WB_HEAD)
            return 0u;
        uint32_t w = rd32_u8(g_wifi_hw.reply_data + g_wifi_hw.reply_pos);
        g_wifi_hw.reply_pos += 4u;
        return w;
    }
    return 0xFFFFFFFFu;
}

VOID gxp_wifi_test_out32(USHORT port, ULONG value) {
    g_wifi_hw.port_writes++;
    if (port < 0x5040u || port > 0x504Cu || (port & 3u) != 0u) {
        g_wifi_hw.bad_port_access++;
        return;
    }
    if (!g_wifi_hw.present) return;
    if (port == 0x5040u && value == GXP_WIFI_G9WB_MAGIC) {
        g_wifi_hw.filling = 1u;
        g_wifi_hw.req_pos = 0u;
        memset(g_wifi_hw.req_words, 0, sizeof(g_wifi_hw.req_words));
    } else if (port == 0x5044u && g_wifi_hw.filling) {
        if (g_wifi_hw.req_pos < 21u)
            g_wifi_hw.req_words[g_wifi_hw.req_pos++] = value;
    } else if (port == 0x5048u) {
        if (value == 0u) {
            g_wifi_hw.aborts++;
            g_wifi_hw.filling = 0u;
            g_wifi_hw.active = 0u;
            g_wifi_hw.reply_ready = 0u;
            memset(g_wifi_hw.req_words, 0, sizeof(g_wifi_hw.req_words));
        } else if (value == 1u && g_wifi_hw.filling) {
            g_wifi_hw.filling = 0u;
            g_wifi_hw.active = 1u;
            g_wifi_hw.sends++;
            g_wifi_hw.last_op = g_wifi_hw.req_words[0];
            g_wifi_hw.last_x = g_wifi_hw.req_words[1];
            g_wifi_hw.last_y = g_wifi_hw.req_words[2];
            if (g_wifi_hw.last_op == GXP_WIFI_OP_DISCONNECT)
                g_wifi_hw.disconnect_sends++;
            memset(g_wifi_hw.last_text, 0, sizeof(g_wifi_hw.last_text));
            for (uint32_t i = 3; i < g_wifi_hw.req_pos && (i - 3) < 16u; ++i) {
                wr32((uint8_t *)g_wifi_hw.last_text + (i - 3) * 4u, g_wifi_hw.req_words[i]);
            }
            g_wifi_hw.last_text[64] = '\0';
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Faithful DXP1 Panel Port Emulator (0x50D0..0x50DC)                         */
/* -------------------------------------------------------------------------- */

static struct {
    ULONG magic;
    ULONG rate;
    ULONG nits;
    ULONG ctl;
    int   drop_magic_second_read;
    int   magic_reads_in_snap;
    int   post_write_failure;
    int   writes_50dc;
    int   bad_port_access;
    ULONG last_write;
} g_panel_hw;

static void panel_hw_reset_live(ULONG nits) {
    memset(&g_panel_hw, 0, sizeof(g_panel_hw));
    g_panel_hw.magic = GXP_PANEL_MAGIC;
    g_panel_hw.rate = 120u;
    g_panel_hw.nits = nits;
    g_panel_hw.ctl = GXP_PANEL_HW_READY;
}

static void panel_hw_reset_absent(void) {
    memset(&g_panel_hw, 0, sizeof(g_panel_hw));
    g_panel_hw.magic = GXP_PANEL_HW_ABSENT;
    g_panel_hw.rate = GXP_PANEL_HW_ABSENT;
    g_panel_hw.nits = GXP_PANEL_HW_ABSENT;
    g_panel_hw.ctl = GXP_PANEL_HW_ABSENT;
}

ULONG gxp_panel_test_in32(ULONG port) {
    if (port == GXP_PANEL_PORT_MAGIC) {
        g_panel_hw.magic_reads_in_snap++;
        if (g_panel_hw.drop_magic_second_read && (g_panel_hw.magic_reads_in_snap % 2) == 0)
            return 0u;
        return g_panel_hw.magic;
    }
    if (port == GXP_PANEL_PORT_RATE) return g_panel_hw.rate;
    if (port == GXP_PANEL_PORT_NITS) return g_panel_hw.nits;
    if (port == GXP_PANEL_PORT_CTL)  return g_panel_hw.ctl;
    g_panel_hw.bad_port_access++;
    return 0xFFFFFFFFu;
}

VOID gxp_panel_test_out32(ULONG port, ULONG value) {
    if (port != GXP_PANEL_PORT_CTL) {
        g_panel_hw.bad_port_access++;
        return;
    }
    g_panel_hw.writes_50dc++;
    g_panel_hw.last_write = value;
    if (g_panel_hw.post_write_failure) {
        g_panel_hw.ctl = GXP_PANEL_HW_FAILURE;
        return;
    }
    if (value == GXP_PANEL_STEP_UP) {
        g_panel_hw.nits += 25u;
    } else if (value == GXP_PANEL_STEP_DOWN && g_panel_hw.nits >= 25u) {
        g_panel_hw.nits -= 25u;
    } else {
        g_panel_hw.bad_port_access++;
    }
}

/* -------------------------------------------------------------------------- */
/* Direct IRP dispatch helpers into verbatim bridge.c                         */
/* -------------------------------------------------------------------------- */

static NTSTATUS load_bridge(void) {
    memset(&g_kern.driver, 0, sizeof(g_kern.driver));
    NTSTATUS st = DriverEntry(&g_kern.driver, NULL);
    g_kern.driver_loaded = NT_SUCCESS(st) ? 1 : 0;
    return st;
}

static void unload_bridge(void) {
    if (g_kern.driver_loaded && g_kern.driver.DriverUnload) {
        g_kern.driver.DriverUnload(&g_kern.driver);
        g_kern.driver_loaded = 0;
    }
}

static NTSTATUS irp_create(FILE_OBJECT *file) {
    IRP irp;
    IO_STACK_LOCATION sl;
    memset(&irp, 0, sizeof(irp));
    memset(&sl, 0, sizeof(sl));
    sl.MajorFunction = IRP_MJ_CREATE;
    sl.DeviceObject = &g_kern.dev_obj;
    sl.FileObject = file;
    irp.CurrentStackLocation = &sl;
    return g_kern.driver.MajorFunction[IRP_MJ_CREATE](&g_kern.dev_obj, &irp);
}

static NTSTATUS irp_cleanup_close(FILE_OBJECT *file) {
    IRP irp;
    IO_STACK_LOCATION sl;
    memset(&irp, 0, sizeof(irp));
    memset(&sl, 0, sizeof(sl));
    sl.MajorFunction = IRP_MJ_CLEANUP;
    sl.DeviceObject = &g_kern.dev_obj;
    sl.FileObject = file;
    irp.CurrentStackLocation = &sl;
    NTSTATUS st = g_kern.driver.MajorFunction[IRP_MJ_CLEANUP](&g_kern.dev_obj, &irp);
    memset(&irp, 0, sizeof(irp));
    sl.MajorFunction = IRP_MJ_CLOSE;
    irp.CurrentStackLocation = &sl;
    (void)g_kern.driver.MajorFunction[IRP_MJ_CLOSE](&g_kern.dev_obj, &irp);
    return st;
}

/* Executes real METHOD_BUFFERED aliasing and inspects post-call SystemBuffer! */
static NTSTATUS irp_ioctl_ex(FILE_OBJECT *file, ULONG code,
                             const void *in_buf, ULONG in_len,
                             void *out_buf, ULONG out_len,
                             ULONG *out_info,
                             uint8_t *sysbuf_after_out, ULONG sysbuf_after_cap) {
    ULONG alloc = in_len > out_len ? in_len : out_len;
    uint8_t *sysbuf = alloc ? (uint8_t *)calloc(1, alloc) : NULL;
    if (in_len && in_buf && sysbuf) memcpy(sysbuf, in_buf, in_len);

    IRP irp;
    IO_STACK_LOCATION sl;
    memset(&irp, 0, sizeof(irp));
    memset(&sl, 0, sizeof(sl));
    sl.MajorFunction = IRP_MJ_DEVICE_CONTROL;
    sl.DeviceObject = &g_kern.dev_obj;
    sl.FileObject = file;
    sl.Parameters.DeviceIoControl.IoControlCode = code;
    sl.Parameters.DeviceIoControl.InputBufferLength = in_len;
    sl.Parameters.DeviceIoControl.OutputBufferLength = out_len;
    irp.CurrentStackLocation = &sl;
    irp.AssociatedIrp.SystemBuffer = sysbuf;

    NTSTATUS st = g_kern.driver.MajorFunction[IRP_MJ_DEVICE_CONTROL](&g_kern.dev_obj, &irp);
    if (out_info) *out_info = (ULONG)irp.IoStatus.Information;
    if (NT_SUCCESS(st) && out_buf && irp.IoStatus.Information > 0 && sysbuf) {
        ULONG copy = (ULONG)irp.IoStatus.Information;
        if (copy > out_len) copy = out_len;
        memcpy(out_buf, sysbuf, copy);
    }
    if (sysbuf_after_out && sysbuf) {
        ULONG copy = alloc < sysbuf_after_cap ? alloc : sysbuf_after_cap;
        memcpy(sysbuf_after_out, sysbuf, copy);
    }
    free(sysbuf);
    return st;
}

static int mem_contains_ascii(const uint8_t *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || nlen > len) return 0;
    for (size_t i = 0; i + nlen <= len; ++i) {
        if (memcmp(buf + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int mem_all_zero(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ++i)
        if (buf[i] != 0u) return 0;
    return 1;
}

/* -------------------------------------------------------------------------- */
/* Simulated Win32 Layer for Verbatim ctl.c (G7CTL.EXE)                       */
/* -------------------------------------------------------------------------- */

#define MAX_VFILES 8
#define MAX_VHANDLES 16

typedef struct {
    int     used;
    char    path[MAX_PATH];
    uint8_t data[4096];
    DWORD   size;
    DWORD   attrs;
} VFile;

typedef struct {
    int         used;
    int         is_device;
    int         vfile_idx;
    DWORD       pos;
    DWORD       access;
    FILE_OBJECT file_obj;
} VHandle;

static struct {
    /* User-mode OS simulation (can diverge GetVersionExA vs RtlGetVersion!) */
    DWORD  rtl_major, rtl_minor, rtl_build;
    WORD   rtl_sp_major;
    BYTE   rtl_product_type;
    int    has_rtl_get_version;

    DWORD  gve_major, gve_minor, gve_build;
    WORD   gve_sp_major;
    BYTE   gve_product_type;
    WORD   native_arch;

    /* Console output capture */
    char   out_buf[8192];
    DWORD  out_len;
    DWORD  last_error;

    /* Virtual filesystem & handles */
    char    exe_path[MAX_PATH];
    char    sys_dir[MAX_PATH];
    VFile   files[MAX_VFILES];
    VHandle handles[MAX_VHANDLES];
    int     open_dev_handles;

    /* Fault injections */
    int     fail_set_attrs;
    DWORD   fail_open_scm_err;
    DWORD   fail_create_svc_err;
    DWORD   override_start_err; /* e.g., 577 KMCS or 1275 blocked */

    /* Simulated SCM service G7 */
    int     svc_exists;
    int     svc_running;
    DWORD   svc_type;
    DWORD   svc_start_type;
    char    svc_name[64];
    char    svc_image[MAX_PATH];
    char    svc_display[128];
} g_w32;

static DWORD ntstatus_to_win32(NTSTATUS st) {
    if (st == STATUS_SUCCESS) return ERROR_SUCCESS;
    if (st == STATUS_ACCESS_DENIED) return ERROR_ACCESS_DENIED;
    if (st == STATUS_NO_SUCH_DEVICE) return ERROR_NO_SUCH_DEVICE;
    if (st == STATUS_NOT_SUPPORTED) return ERROR_NOT_SUPPORTED;
    if (st == STATUS_SHARING_VIOLATION) return ERROR_SHARING_VIOLATION;
    if (st == STATUS_DEVICE_BUSY) return ERROR_BUSY;
    if (st == STATUS_DEVICE_NOT_READY) return ERROR_NOT_READY;
    if (st == STATUS_INFO_LENGTH_MISMATCH) return ERROR_BAD_LENGTH;
    if (st == STATUS_BUFFER_TOO_SMALL) return ERROR_INSUFFICIENT_BUFFER;
    if (st == STATUS_IO_DEVICE_ERROR) return ERROR_IO_DEVICE;
    return ERROR_INVALID_PARAMETER;
}

static void w32_build_fake_pe(uint8_t *buf, DWORD *out_sz,
                              uint16_t machine, uint16_t magic,
                              uint16_t subsys, uint16_t sub_maj, uint16_t sub_min) {
    memset(buf, 0, 512);
    buf[0] = 'M'; buf[1] = 'Z';
    wr32(buf + 0x3C, 0x80u);
    buf[0x80] = 'P'; buf[0x81] = 'E'; buf[0x82] = 0; buf[0x83] = 0;
    buf[0x84] = (uint8_t)(machine & 0xFFu);
    buf[0x85] = (uint8_t)(machine >> 8);
    uint8_t *opt = buf + 0x80 + 24;
    opt[0] = (uint8_t)(magic & 0xFFu);
    opt[1] = (uint8_t)(magic >> 8);
    opt[48] = (uint8_t)(sub_maj & 0xFFu);
    opt[49] = (uint8_t)(sub_maj >> 8);
    opt[50] = (uint8_t)(sub_min & 0xFFu);
    opt[51] = (uint8_t)(sub_min >> 8);
    opt[68] = (uint8_t)(subsys & 0xFFu);
    opt[69] = (uint8_t)(subsys >> 8);
    *out_sz = 512u;
}

static int w32_find_file(const char *path) {
    for (int i = 0; i < MAX_VFILES; ++i) {
        if (g_w32.files[i].used && strcasecmp(g_w32.files[i].path, path) == 0)
            return i;
    }
    return -1;
}

static void w32_put_file(const char *path, const uint8_t *data, DWORD sz) {
    int idx = w32_find_file(path);
    if (idx < 0) {
        for (int i = 0; i < MAX_VFILES; ++i) {
            if (!g_w32.files[i].used) { idx = i; break; }
        }
    }
    if (idx < 0) abort();
    g_w32.files[idx].used = 1;
    strncpy(g_w32.files[idx].path, path, MAX_PATH - 1);
    g_w32.files[idx].path[MAX_PATH - 1] = '\0';
    memcpy(g_w32.files[idx].data, data, sz);
    g_w32.files[idx].size = sz;
    g_w32.files[idx].attrs = FILE_ATTRIBUTE_NORMAL;
}

static void w32_reset(DWORD major, DWORD minor, DWORD build, WORD sp, BYTE ptype) {
    memset(&g_w32, 0, sizeof(g_w32));
    g_w32.rtl_major = g_w32.gve_major = major;
    g_w32.rtl_minor = g_w32.gve_minor = minor;
    g_w32.rtl_build = g_w32.gve_build = build;
    g_w32.rtl_sp_major = g_w32.gve_sp_major = sp;
    g_w32.rtl_product_type = g_w32.gve_product_type = ptype;
    g_w32.has_rtl_get_version = 1;
    g_w32.native_arch = PROCESSOR_ARCHITECTURE_AMD64;
    strcpy(g_w32.exe_path, "D:\\GLASS7\\G7CTL.EXE");
    strcpy(g_w32.sys_dir, "C:\\Windows\\System32");

    uint8_t pe[512];
    DWORD sz = 0;
    w32_build_fake_pe(pe, &sz, 0x8664u, 0x020Bu, 1u, 6u, 0u);
    w32_put_file("D:\\GLASS7\\G7.SYS", pe, sz);
}

static DWORD WINAPI fake_ntdll_RtlGetVersion(GXP_RTL_OSVERSIONINFOEXW *wex) {
    if (!wex || wex->dwOSVersionInfoSize < sizeof(GXP_RTL_OSVERSIONINFOEXW))
        return 0xC000000Du;
    wex->dwPlatformId = VER_PLATFORM_WIN32_NT;
    wex->dwMajorVersion = g_w32.rtl_major;
    wex->dwMinorVersion = g_w32.rtl_minor;
    wex->dwBuildNumber = g_w32.rtl_build;
    wex->wServicePackMajor = g_w32.rtl_sp_major;
    wex->wServicePackMinor = 0u;
    wex->wProductType = g_w32.rtl_product_type;
    return 0u;
}

static VOID WINAPI fake_k32_GetNativeSystemInfo(LPSYSTEM_INFO si) {
    memset(si, 0, sizeof(*si));
    si->wProcessorArchitecture = g_w32.native_arch;
}

static int g_mod_ntdll = 1;
static int g_mod_k32 = 2;
static int g_scm_handle = 3;
static int g_svc_handle = 4;

BOOL g7_w32_GetVersionExA(OSVERSIONINFOA *info) {
    info->dwPlatformId = VER_PLATFORM_WIN32_NT;
    info->dwMajorVersion = g_w32.gve_major;
    info->dwMinorVersion = g_w32.gve_minor;
    info->dwBuildNumber = g_w32.gve_build;
    if (info->dwOSVersionInfoSize >= sizeof(OSVERSIONINFOEXA)) {
        OSVERSIONINFOEXA *ex = (OSVERSIONINFOEXA *)info;
        ex->wServicePackMajor = g_w32.gve_sp_major;
        ex->wServicePackMinor = 0u;
        ex->wProductType = g_w32.gve_product_type;
    }
    return TRUE;
}

VOID g7_w32_GetSystemInfo(LPSYSTEM_INFO si) {
    memset(si, 0, sizeof(*si));
    si->wProcessorArchitecture = g_w32.native_arch;
}

HMODULE g7_w32_GetModuleHandleA(LPCSTR name) {
    if (!name) return NULL;
    if (strcasecmp(name, "ntdll.dll") == 0) return &g_mod_ntdll;
    if (strcasecmp(name, "kernel32.dll") == 0) return &g_mod_k32;
    return NULL;
}

FARPROC g7_w32_GetProcAddress(HMODULE mod, LPCSTR name) {
    if (mod == &g_mod_ntdll && strcmp(name, "RtlGetVersion") == 0 && g_w32.has_rtl_get_version)
        return (FARPROC)fake_ntdll_RtlGetVersion;
    if (mod == &g_mod_k32 && strcmp(name, "GetNativeSystemInfo") == 0)
        return (FARPROC)fake_k32_GetNativeSystemInfo;
    return NULL;
}

HANDLE g7_w32_GetStdHandle(DWORD id) {
    (void)id;
    return (HANDLE)(intptr_t)1;
}

BOOL g7_w32_WriteFile(HANDLE h, const void *buf, DWORD len, LPDWORD done, LPVOID ovl) {
    (void)h; (void)ovl;
    DWORD room = (DWORD)(sizeof(g_w32.out_buf) - 1u - g_w32.out_len);
    DWORD cp = len < room ? len : room;
    if (cp) {
        memcpy(g_w32.out_buf + g_w32.out_len, buf, cp);
        g_w32.out_len += cp;
        g_w32.out_buf[g_w32.out_len] = '\0';
    }
    if (done) *done = len;
    return TRUE;
}

int g7_w32_wvsprintfA(LPSTR out, LPCSTR fmt, va_list ap) {
    return vsnprintf(out, 160, fmt, ap);
}

int g7_w32_lstrlenA(LPCSTR s) { return s ? (int)strlen(s) : 0; }
LPSTR g7_w32_lstrcatA(LPSTR dst, LPCSTR src) { return strcat(dst, src); }
int g7_w32_lstrcmpA(LPCSTR a, LPCSTR b) { return strcmp(a, b); }
int g7_w32_lstrcmpiA(LPCSTR a, LPCSTR b) { return strcasecmp(a, b); }

int g7_w32_lstrcmpiW(LPCWSTR a, LPCWSTR b) {
    while (*a && *b) {
        wint_t ca = towlower((wint_t)*a++);
        wint_t cb = towlower((wint_t)*b++);
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (int)towlower((wint_t)*a) - (int)towlower((wint_t)*b);
}

LPSTR g7_w32_CharNextA(LPCSTR s) { return (LPSTR)(*s ? s + 1 : s); }

DWORD g7_w32_GetModuleFileNameA(HMODULE mod, LPSTR buf, DWORD cap) {
    (void)mod;
    size_t n = strlen(g_w32.exe_path);
    if (n >= cap) return 0u;
    memcpy(buf, g_w32.exe_path, n + 1);
    return (DWORD)n;
}

UINT g7_w32_GetSystemDirectoryA(LPSTR buf, UINT cap) {
    size_t n = strlen(g_w32.sys_dir);
    if (n >= cap) return 0u;
    memcpy(buf, g_w32.sys_dir, n + 1);
    return (UINT)n;
}

HANDLE g7_w32_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPVOID sec,
                          DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)share; (void)sec; (void)disp; (void)flags; (void)tmpl;
    if (strcasecmp(name, GXP_PATH) == 0) {
        if (!g_kern.driver_loaded || !g_kern.link_alive) {
            g_w32.last_error = ERROR_FILE_NOT_FOUND;
            return INVALID_HANDLE_VALUE;
        }
        int slot = -1;
        for (int i = 0; i < MAX_VHANDLES; ++i)
            if (!g_w32.handles[i].used) { slot = i; break; }
        if (slot < 0) { g_w32.last_error = ERROR_NOT_READY; return INVALID_HANDLE_VALUE; }
        VHandle *vh = &g_w32.handles[slot];
        memset(vh, 0, sizeof(*vh));
        NTSTATUS st = irp_create(&vh->file_obj);
        if (!NT_SUCCESS(st)) {
            g_w32.last_error = ntstatus_to_win32(st);
            return INVALID_HANDLE_VALUE;
        }
        vh->used = 1;
        vh->is_device = 1;
        vh->access = access;
        g_w32.open_dev_handles++;
        g_w32.last_error = ERROR_SUCCESS;
        return (HANDLE)vh;
    }

    int fidx = w32_find_file(name);
    if (fidx < 0) {
        g_w32.last_error = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    int slot = -1;
    for (int i = 0; i < MAX_VHANDLES; ++i)
        if (!g_w32.handles[i].used) { slot = i; break; }
    if (slot < 0) return INVALID_HANDLE_VALUE;
    VHandle *vh = &g_w32.handles[slot];
    memset(vh, 0, sizeof(*vh));
    vh->used = 1;
    vh->is_device = 0;
    vh->vfile_idx = fidx;
    g_w32.last_error = ERROR_SUCCESS;
    return (HANDLE)vh;
}

BOOL g7_w32_ReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD got, LPVOID ovl) {
    (void)ovl;
    VHandle *vh = (VHandle *)h;
    if (!vh || !vh->used || vh->is_device) return FALSE;
    VFile *vf = &g_w32.files[vh->vfile_idx];
    DWORD rem = (vh->pos < vf->size) ? (vf->size - vh->pos) : 0u;
    DWORD n = len < rem ? len : rem;
    if (n) memcpy(buf, vf->data + vh->pos, n);
    vh->pos += n;
    if (got) *got = n;
    return TRUE;
}

BOOL g7_w32_CloseHandle(HANDLE h) {
    VHandle *vh = (VHandle *)h;
    if (!vh || !vh->used) return FALSE;
    if (vh->is_device) {
        if (g_kern.driver_loaded) (void)irp_cleanup_close(&vh->file_obj);
        if (g_w32.open_dev_handles > 0) g_w32.open_dev_handles--;
    }
    vh->used = 0;
    return TRUE;
}

BOOL g7_w32_CopyFileA(LPCSTR src_p, LPCSTR dst_p, BOOL fail_if_exists) {
    int si = w32_find_file(src_p);
    if (si < 0) { g_w32.last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    if (fail_if_exists && w32_find_file(dst_p) >= 0) {
        g_w32.last_error = ERROR_FILE_EXISTS;
        return FALSE;
    }
    w32_put_file(dst_p, g_w32.files[si].data, g_w32.files[si].size);
    g_w32.last_error = ERROR_SUCCESS;
    return TRUE;
}

BOOL g7_w32_SetFileAttributesA(LPCSTR path, DWORD attrs) {
    if (g_w32.fail_set_attrs) { g_w32.last_error = ERROR_ACCESS_DENIED; return FALSE; }
    int idx = w32_find_file(path);
    if (idx < 0) { g_w32.last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    g_w32.files[idx].attrs = attrs;
    return TRUE;
}

BOOL g7_w32_DeleteFileA(LPCSTR path) {
    int idx = w32_find_file(path);
    if (idx < 0) { g_w32.last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    g_w32.files[idx].used = 0;
    return TRUE;
}

BOOL g7_w32_DeviceIoControl(HANDLE h, DWORD code, LPVOID in_buf, DWORD in_len,
                            LPVOID out_buf, DWORD out_len, LPDWORD bytes, LPVOID ovl) {
    (void)ovl;
    VHandle *vh = (VHandle *)h;
    if (!vh || !vh->used || !vh->is_device || !g_kern.driver_loaded) {
        g_w32.last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    /* Enforce NT I/O Manager RequiredAccess check on IOCTL bits [15:14]. */
    DWORD req_access = (code >> 14) & 3u;
    if ((req_access & 1u) && !(vh->access & GENERIC_READ)) {
        g_w32.last_error = ERROR_ACCESS_DENIED;
        return FALSE;
    }
    if ((req_access & 2u) && !(vh->access & GENERIC_WRITE)) {
        g_w32.last_error = ERROR_ACCESS_DENIED;
        return FALSE;
    }
    ULONG info = 0;
    NTSTATUS st = irp_ioctl_ex(&vh->file_obj, code, in_buf, in_len, out_buf, out_len,
                               &info, NULL, 0);
    if (bytes) *bytes = info;
    if (!NT_SUCCESS(st)) {
        g_w32.last_error = ntstatus_to_win32(st);
        return FALSE;
    }
    g_w32.last_error = ERROR_SUCCESS;
    return TRUE;
}

DWORD g7_w32_GetLastError(VOID) { return g_w32.last_error; }
VOID g7_w32_Sleep(DWORD ms) { (void)ms; }

SC_HANDLE g7_w32_OpenSCManagerA(LPCSTR machine, LPCSTR db, DWORD access) {
    (void)machine; (void)db; (void)access;
    if (g_w32.fail_open_scm_err) {
        g_w32.last_error = g_w32.fail_open_scm_err;
        return NULL;
    }
    g_w32.last_error = ERROR_SUCCESS;
    return (SC_HANDLE)&g_scm_handle;
}

SC_HANDLE g7_w32_CreateServiceA(SC_HANDLE scm, LPCSTR name, LPCSTR display,
                                DWORD access, DWORD svc_type, DWORD start_type,
                                DWORD err_ctl, LPCSTR bin_path, LPCSTR load_grp,
                                LPDWORD tag_id, LPCSTR deps, LPCSTR start_name, LPCSTR pass) {
    (void)scm; (void)access; (void)err_ctl; (void)load_grp;
    (void)tag_id; (void)deps; (void)start_name; (void)pass;
    if (g_w32.fail_create_svc_err) {
        g_w32.last_error = g_w32.fail_create_svc_err;
        return NULL;
    }
    if (g_w32.svc_exists) {
        g_w32.last_error = ERROR_SERVICE_EXISTS;
        return NULL;
    }
    g_w32.svc_exists = 1;
    g_w32.svc_running = 0;
    g_w32.svc_type = svc_type;
    g_w32.svc_start_type = start_type;
    strncpy(g_w32.svc_name, name, sizeof(g_w32.svc_name) - 1);
    strncpy(g_w32.svc_image, bin_path, sizeof(g_w32.svc_image) - 1);
    strncpy(g_w32.svc_display, display, sizeof(g_w32.svc_display) - 1);
    g_w32.last_error = ERROR_SUCCESS;
    return (SC_HANDLE)&g_svc_handle;
}

SC_HANDLE g7_w32_OpenServiceA(SC_HANDLE scm, LPCSTR name, DWORD access) {
    (void)scm; (void)access;
    if (!g_w32.svc_exists || strcasecmp(g_w32.svc_name, name) != 0) {
        g_w32.last_error = ERROR_SERVICE_DOES_NOT_EXIST;
        return NULL;
    }
    g_w32.last_error = ERROR_SUCCESS;
    return (SC_HANDLE)&g_svc_handle;
}

BOOL g7_w32_StartServiceA(SC_HANDLE svc, DWORD argc, LPCSTR *argv) {
    (void)svc; (void)argc; (void)argv;
    if (!g_w32.svc_exists) { g_w32.last_error = ERROR_SERVICE_DOES_NOT_EXIST; return FALSE; }
    if (g_w32.override_start_err) {
        g_w32.last_error = g_w32.override_start_err;
        return FALSE;
    }
    if (w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0) {
        g_w32.last_error = ERROR_FILE_NOT_FOUND;
        return FALSE;
    }
    NTSTATUS st = load_bridge();
    if (!NT_SUCCESS(st)) {
        g_w32.last_error = ntstatus_to_win32(st);
        return FALSE;
    }
    g_w32.svc_running = 1;
    g_w32.last_error = ERROR_SUCCESS;
    return TRUE;
}

BOOL g7_w32_ControlService(SC_HANDLE svc, DWORD ctl, LPSERVICE_STATUS st) {
    (void)svc;
    if (!g_w32.svc_exists) { g_w32.last_error = ERROR_SERVICE_DOES_NOT_EXIST; return FALSE; }
    if (ctl == SERVICE_CONTROL_STOP) {
        if (!g_w32.svc_running) {
            g_w32.last_error = ERROR_SERVICE_NOT_ACTIVE;
            return FALSE;
        }
        /* Mirror NT kernel: cannot unload driver while open handles exist. */
        if (g_w32.open_dev_handles > 0) {
            st->dwCurrentState = SERVICE_RUNNING;
            return TRUE;
        }
        unload_bridge();
        g_w32.svc_running = 0;
        st->dwCurrentState = SERVICE_STOPPED;
        return TRUE;
    }
    return FALSE;
}

BOOL g7_w32_QueryServiceStatus(SC_HANDLE svc, LPSERVICE_STATUS st) {
    (void)svc;
    if (!g_w32.svc_exists) { g_w32.last_error = ERROR_SERVICE_DOES_NOT_EXIST; return FALSE; }
    memset(st, 0, sizeof(*st));
    st->dwServiceType = g_w32.svc_type;
    st->dwCurrentState = g_w32.svc_running ? SERVICE_RUNNING : SERVICE_STOPPED;
    return TRUE;
}

BOOL g7_w32_QueryServiceConfigA(SC_HANDLE svc, LPQUERY_SERVICE_CONFIGA cfg,
                                DWORD buf_sz, LPDWORD needed) {
    (void)svc; (void)buf_sz;
    if (!g_w32.svc_exists) { g_w32.last_error = ERROR_SERVICE_DOES_NOT_EXIST; return FALSE; }
    memset(cfg, 0, sizeof(*cfg));
    cfg->dwServiceType = g_w32.svc_type;
    cfg->dwStartType = g_w32.svc_start_type;
    cfg->lpBinaryPathName = g_w32.svc_image;
    cfg->lpDisplayName = g_w32.svc_display;
    if (needed) *needed = (DWORD)sizeof(*cfg);
    return TRUE;
}

BOOL g7_w32_DeleteService(SC_HANDLE svc) {
    (void)svc;
    if (!g_w32.svc_exists) { g_w32.last_error = ERROR_SERVICE_DOES_NOT_EXIST; return FALSE; }
    g_w32.svc_exists = 0;
    g_w32.svc_running = 0;
    return TRUE;
}

BOOL g7_w32_CloseServiceHandle(SC_HANDLE h) { (void)h; return TRUE; }

static int run_ctl(const WCHAR *arg1) {
    g_w32.out_len = 0;
    g_w32.out_buf[0] = '\0';
    WCHAR *argv[2] = { (WCHAR *)L"G7CTL.EXE", (WCHAR *)arg1 };
    return g7ctl_run(arg1 ? 2 : 1, argv);
}

/* -------------------------------------------------------------------------- */
/* End-to-End Test Scenarios                                                  */
/* -------------------------------------------------------------------------- */

static void test_scenario_1_kernel_os_matrix(void) {
    ++g_scenarios;
    /* NT 6.x ABI compatibility cases, including non-target versions */
    const struct { ULONG min, bld; USHORT sp; } ok_cases[] = {
        { 0u, 6000u, 0u }, /* Vista RTM */
        { 0u, 6002u, 2u }, /* Vista SP2 */
        { 1u, 7600u, 0u }, /* Windows 7 RTM */
        { 1u, 7601u, 1u }, /* Windows 7 SP1 */
        { 2u, 9200u, 0u }, /* NT 6.2 compatibility */
        { 3u, 9600u, 0u }, /* Windows 8.1 */
    };
    for (size_t i = 0; i < sizeof(ok_cases) / sizeof(ok_cases[0]); ++i) {
        kern_reset_defaults();
        wifi_hw_reset(1);
        panel_hw_reset_live(150u);
        g_kern.os_major = 6u;
        g_kern.os_minor = ok_cases[i].min;
        g_kern.os_build = ok_cases[i].bld;
        g_kern.os_sp_major = ok_cases[i].sp;
        NTSTATUS st = load_bridge();
        CHECK("B-OS01", st == STATUS_SUCCESS, "NT 6.0-6.3 Workstation must load");
        CHECK("B-AD02", g_kern.mm_mapped == 1 && g_kern.dev_alive == 1 && g_kern.link_alive == 1,
              "active bridge must map ROM, create device and symbolic link");
        unload_bridge();
        CHECK("B-AD02", g_kern.mm_mapped == 0 && g_kern.dev_alive == 0 && g_kern.link_alive == 0,
              "unload must unmap ROM, delete device and symbolic link");
    }

    /* Rejected OS matrix */
    const struct { ULONG maj, min, bld; UCHAR ptype; NTSTATUS rvs; } bad_cases[] = {
        { 5u,  0u, 2195u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* Win2K */
        { 5u,  1u, 2600u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* WinXP */
        { 5u,  2u, 3790u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* XP x64 */
        { 6u,  4u, 9841u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* NT 6.4 */
        { 10u, 0u, 19045u, VER_NT_WORKSTATION, STATUS_SUCCESS },      /* Win10 */
        { 10u, 0u, 22631u, VER_NT_WORKSTATION, STATUS_SUCCESS },      /* Win11 */
        { 6u,  0u, 6002u, VER_NT_SERVER, STATUS_SUCCESS },            /* Server 2008 */
        { 6u,  1u, 7601u, VER_NT_SERVER, STATUS_SUCCESS },            /* Server 2008 R2 */
        { 6u,  2u, 9200u, VER_NT_DOMAIN_CONTROLLER, STATUS_SUCCESS }, /* Server 2012 DC */
        { 6u,  3u, 9600u, VER_NT_SERVER, STATUS_SUCCESS },            /* Server 2012 R2 */
        { 6u,  0u, 5999u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* Pre-RTM Vista */
        { 6u,  1u, 7599u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* Pre-RTM Win7 */
        { 6u,  2u, 9199u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* Pre-RTM Win8 */
        { 6u,  3u, 9599u, VER_NT_WORKSTATION, STATUS_SUCCESS },       /* Pre-RTM Win8.1 */
        { 6u,  1u, 7601u, VER_NT_WORKSTATION, STATUS_UNSUCCESSFUL },  /* RtlGetVersion error */
    };
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); ++i) {
        kern_reset_defaults();
        g_kern.os_major = bad_cases[i].maj;
        g_kern.os_minor = bad_cases[i].min;
        g_kern.os_build = bad_cases[i].bld;
        g_kern.os_product_type = bad_cases[i].ptype;
        g_kern.rtl_ver_status = bad_cases[i].rvs;
        NTSTATUS st = load_bridge();
        CHECK("B-OS01", st == STATUS_NOT_SUPPORTED, "unsupported OS must fail STATUS_NOT_SUPPORTED");
        CHECK("B-OS02", g_kern.mm_map_calls == 0, "unsupported OS must reject before MmMapIoSpace");
    }
}

static void test_scenario_2_hw_admission_and_rollback(void) {
    ++g_scenarios;

    /* MmMapIoSpace failure */
    kern_reset_defaults();
    g_kern.fail_mm_map = 1;
    CHECK("B-AD01", load_bridge() == STATUS_INSUFFICIENT_RESOURCES, "MmMapIoSpace NULL -> INSUFFICIENT_RESOURCES");

    /* Corrupt banner */
    kern_reset_defaults();
    g_kern.rom[0x1000] = 'X';
    CHECK("B-AD01", load_bridge() == STATUS_NO_SUCH_DEVICE, "corrupt ROM banner rejected");
    CHECK("B-AD02", g_kern.mm_map_calls == 1 && g_kern.mm_unmap_calls == 1, "corrupt banner unmaps ROM");

    /* Wrong GXP1 signature */
    kern_reset_defaults();
    wr32(g_kern.rom + 0x0080, 0x32505847u);
    CHECK("B-AD01", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0, "wrong GXP1 magic rejected");

    /* Wrong board ID (generic / other board) with valid checksum */
    kern_reset_defaults();
    wr32(g_kern.rom + 0x0080 + 16, 0x47u);
    uint32_t sum = 0;
    for (int i = 0; i < 7; ++i) sum += rd32_u8(g_kern.rom + 0x0080 + 4 * i);
    wr32(g_kern.rom + 0x0080 + 28, (uint32_t)(0u - sum));
    CHECK("B-AD01", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0, "non-J516c board rejected");

    /* Unknown capability bit (0x10) with valid checksum */
    kern_reset_defaults();
    rom_populate_valid_j516c(0x17u, 1);
    CHECK("B-AD01", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0, "unknown cap bit rejected");

    /* Zero capabilities */
    kern_reset_defaults();
    rom_populate_valid_j516c(0u, 1);
    CHECK("B-AD01", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0, "zero caps rejected");

    /* Bad checksum */
    kern_reset_defaults();
    g_kern.rom[0x0080 + 28] ^= 1u;
    CHECK("B-AD01", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0, "bad checksum rejected");

    /* IoCreateDevice failure cleans up ROM mapping */
    kern_reset_defaults();
    g_kern.fail_create_dev = STATUS_INSUFFICIENT_RESOURCES;
    CHECK("B-AD02", load_bridge() == STATUS_INSUFFICIENT_RESOURCES && g_kern.mm_mapped == 0,
          "IoCreateDevice failure unmaps ROM");

    /* IoCreateSymbolicLink failure cleans up device AND ROM mapping */
    kern_reset_defaults();
    g_kern.fail_create_link = STATUS_ACCESS_DENIED;
    CHECK("B-AD02", load_bridge() == STATUS_ACCESS_DENIED &&
                    g_kern.dev_alive == 0 && g_kern.mm_mapped == 0,
          "IoCreateSymbolicLink failure deletes device and unmaps ROM");
}

static void test_scenario_3_access_irql_and_no_gpu(void) {
    ++g_scenarios;
    kern_reset_defaults();
    wifi_hw_reset(1);
    panel_hw_reset_live(120u);
    CHECK("B-AD01", load_bridge() == STATUS_SUCCESS, "load bridge with 0x0F ROM caps");

    FILE_OBJECT f;
    memset(&f, 0, sizeof(f));

    /* Non-admin / UAC non-elevated split token */
    g_kern.is_admin = FALSE;
    CHECK("B-AD03", irp_create(&f) == STATUS_ACCESS_DENIED && f.FsContext == NULL,
          "non-admin / non-elevated UAC denied");

    /* NULL subject token */
    g_kern.is_admin = TRUE;
    g_kern.null_token = TRUE;
    CHECK("B-AD03", irp_create(&f) == STATUS_ACCESS_DENIED, "NULL subject token denied safely");
    g_kern.null_token = FALSE;

    /* Secondary file name / RelatedFileObject */
    f.FileName.Length = 4;
    CHECK("B-AD03", irp_create(&f) == STATUS_ACCESS_DENIED, "secondary path denied");
    f.FileName.Length = 0;
    f.RelatedFileObject = &f;
    CHECK("B-AD03", irp_create(&f) == STATUS_ACCESS_DENIED, "related file object denied");
    f.RelatedFileObject = NULL;

    /* Elevated IRQL */
    g_kern.irql = DISPATCH_LEVEL;
    CHECK("B-AD04", irp_create(&f) == STATUS_INVALID_DEVICE_STATE, "DISPATCH_LEVEL rejected");
    g_kern.irql = PASSIVE_LEVEL;

    /* NULL FileObject */
    CHECK("B-AD04", irp_create(NULL) == STATUS_INVALID_PARAMETER, "NULL FileObject rejected");

    /* Valid elevated create */
    CHECK("B-AD03", irp_create(&f) == STATUS_SUCCESS && f.FsContext != NULL, "elevated admin admitted");

    /* GXP_IOCTL_INFO masks off GXP_CAP_GPU even though ROM had 0x0F */
    GXP_INFO info;
    ULONG done = 0;
    CHECK("B-AD05", irp_ioctl_ex(&f, GXP_IOCTL_INFO, NULL, 0, &info, sizeof(info), &done, NULL, 0) == STATUS_SUCCESS &&
                    done == sizeof(info) && info.version == 1u && info.chip == 0x6031u &&
                    info.board == 0x46u && info.capabilities == 0x07u,
          "GXP_IOCTL_INFO masks out GXP_CAP_GPU");
    CHECK("B-AD06", irp_ioctl_ex(&f, GXP_IOCTL_INFO, NULL, 0, &info, 12u, &done, NULL, 0) == STATUS_INFO_LENGTH_MISMATCH,
          "GXP_IOCTL_INFO rejects wrong length");

    /* GXP_IOCTL_GPU returns STATUS_NOT_SUPPORTED and scrubs input */
    uint8_t gpu_in[32], sys_after[32];
    memset(gpu_in, 0x5Au, sizeof(gpu_in));
    CHECK("B-AD05", irp_ioctl_ex(&f, GXP_IOCTL_GPU, gpu_in, sizeof(gpu_in), gpu_in, sizeof(gpu_in),
                                 &done, sys_after, sizeof(sys_after)) == STATUS_NOT_SUPPORTED &&
                    done == 0u && mem_all_zero(sys_after, sizeof(sys_after)),
          "GXP_IOCTL_GPU returns STATUS_NOT_SUPPORTED and wipes input");

    /* Non-zero input on read-only IOCTL rejected and wiped */
    CHECK("B-AD06", irp_ioctl_ex(&f, GXP_IOCTL_INFO, gpu_in, 16u, &info, sizeof(info),
                                 &done, sys_after, 16u) == STATUS_INVALID_PARAMETER &&
                    mem_all_zero(sys_after, 16u),
          "non-zero input on GXP_IOCTL_INFO rejected and wiped");

    /* Unknown IOCTL rejected */
    CHECK("B-AD06", irp_ioctl_ex(&f, GXP_READ(0x999u), NULL, 0, &info, sizeof(info), &done, NULL, 0) == STATUS_INVALID_DEVICE_REQUEST,
          "unknown IOCTL returns STATUS_INVALID_DEVICE_REQUEST");

    /* Cleanup invalidates handle against post-cleanup IOCTL reuse */
    CHECK("B-AD04", irp_cleanup_close(&f) == STATUS_SUCCESS && f.FsContext == NULL, "cleanup clears FsContext");
    CHECK("B-AD04", irp_ioctl_ex(&f, GXP_IOCTL_INFO, NULL, 0, &info, sizeof(info), &done, NULL, 0) == STATUS_INVALID_PARAMETER,
          "post-cleanup handle reuse rejected");

    unload_bridge();
}

static void test_scenario_4_smc_and_trackpad(void) {
    ++g_scenarios;
    kern_reset_defaults();
    CHECK("B-TM02", load_bridge() == STATUS_SUCCESS, "load bridge for telemetry");

    FILE_OBJECT f;
    memset(&f, 0, sizeof(f));
    CHECK("B-TM02", irp_create(&f) == STATUS_SUCCESS, "open telemetry handle");

    uint8_t rom_before[0x80];
    memcpy(rom_before, g_kern.rom, sizeof(rom_before));

    uint8_t smc[32], tp[16];
    ULONG done = 0;

    /* Valid 32B G9SM read-only snapshot */
    CHECK("B-TM02", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, sizeof(smc), &done, NULL, 0) == STATUS_SUCCESS &&
                    done == 32u && rd32_u8(smc) == 0x4d533947u && rd32_u8(smc + 8) == 42u,
          "valid G9SM snapshot succeeds");
    CHECK("B-TM02", memcmp(rom_before, g_kern.rom, sizeof(rom_before)) == 0,
          "SMC snapshot never mutates ROM (strictly read-only)");

    /* SMC wrong output size */
    CHECK("B-TM01", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, 16u, &done, NULL, 0) == STATUS_INFO_LENGTH_MISMATCH,
          "SMC wrong size rejected");

    /* SMC odd/zero seq -> STATUS_DEVICE_NOT_READY */
    wr32(g_kern.rom + 8, 43u);
    CHECK("B-TM02", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, sizeof(smc), &done, NULL, 0) == STATUS_DEVICE_NOT_READY,
          "SMC odd seq rejected");
    wr32(g_kern.rom + 8, 0u);
    CHECK("B-TM02", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, sizeof(smc), &done, NULL, 0) == STATUS_DEVICE_NOT_READY,
          "SMC zero seq rejected");
    wr32(g_kern.rom + 8, 44u);

    /* SMC bad validity bit / non-zero reserved / bad magic */
    wr32(g_kern.rom + 4, 0x04002001u); /* bit 26 unknown */
    CHECK("B-TM02", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, sizeof(smc), &done, NULL, 0) == STATUS_DEVICE_DATA_ERROR,
          "SMC unknown valid flag rejected");
    wr32(g_kern.rom + 4, 0x03ff2001u);
    wr32(g_kern.rom + 28, 1u); /* reserved != 0 */
    CHECK("B-TM02", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, sizeof(smc), &done, NULL, 0) == STATUS_DEVICE_DATA_ERROR,
          "SMC non-zero reserved rejected");

    /* Trackpad G9TP: 0, odd, and 0xFFFFFFFF counter wraparound */
    const uint32_t tp_counters[] = { 0u, 1u, 0xFFFFFFFFu };
    for (size_t i = 0; i < 3; ++i) {
        wr32(g_kern.rom + 0x48, tp_counters[i]);
        CHECK("B-TM03", irp_ioctl_ex(&f, GXP_IOCTL_TRACKPAD, NULL, 0, tp, sizeof(tp), &done, NULL, 0) == STATUS_SUCCESS &&
                        done == 16u && rd32_u8(tp + 8) == tp_counters[i],
              "G9TP accepts zero/odd/wraparound counters");
    }

    /* Trackpad bad header / reserved */
    wr32(g_kern.rom + 0x44, 0x00021001u);
    CHECK("B-TM03", irp_ioctl_ex(&f, GXP_IOCTL_TRACKPAD, NULL, 0, tp, sizeof(tp), &done, NULL, 0) == STATUS_DEVICE_DATA_ERROR,
          "G9TP unknown flag rejected");
    wr32(g_kern.rom + 0x44, 0x00011001u);
    wr32(g_kern.rom + 0x4c, 1u);
    CHECK("B-TM03", irp_ioctl_ex(&f, GXP_IOCTL_TRACKPAD, NULL, 0, tp, sizeof(tp), &done, NULL, 0) == STATUS_DEVICE_DATA_ERROR,
          "G9TP non-zero reserved rejected");

    (void)irp_cleanup_close(&f);
    unload_bridge();

    /* Unoffered SMC/Trackpad capability bits return STATUS_NOT_SUPPORTED */
    kern_reset_defaults();
    rom_populate_valid_j516c(GXP_CAP_WIFI, 1);
    CHECK("B-TM01", load_bridge() == STATUS_SUCCESS, "load bridge with WIFI-only cap");
    memset(&f, 0, sizeof(f));
    (void)irp_create(&f);
    CHECK("B-TM01", irp_ioctl_ex(&f, GXP_IOCTL_SMC, NULL, 0, smc, sizeof(smc), &done, NULL, 0) == STATUS_NOT_SUPPORTED,
          "unoffered SMC returns STATUS_NOT_SUPPORTED");
    CHECK("B-TM01", irp_ioctl_ex(&f, GXP_IOCTL_TRACKPAD, NULL, 0, tp, sizeof(tp), &done, NULL, 0) == STATUS_NOT_SUPPORTED,
          "unoffered Trackpad returns STATUS_NOT_SUPPORTED");
    (void)irp_cleanup_close(&f);
    unload_bridge();
}

static void wifi_init_req(GXP_WIFI_REQ *r, ULONG cmd) {
    memset(r, 0, sizeof(*r));
    r->version = GXP_WIFI_ABI_VERSION;
    r->size = (ULONG)sizeof(*r);
    r->cmd = cmd;
}

static void test_scenario_5_wifi_and_credential_clearing(void) {
    ++g_scenarios;
    const char *secret = "SynthPass_987654321!";
    uint8_t sys_after[128];
    ULONG done = 0;

    /* Missing BIOS G9WB magic -> STATUS_NOT_SUPPORTED AND scrubs passphrase! */
    kern_reset_defaults();
    rom_populate_valid_j516c(GXP_CAP_SMC | GXP_CAP_WIFI, 0);
    wifi_hw_reset(1);
    CHECK("B-WF01", load_bridge() == STATUS_SUCCESS, "load without G9WB BIOS magic");
    FILE_OBJECT fa, fb;
    memset(&fa, 0, sizeof(fa));
    memset(&fb, 0, sizeof(fb));
    (void)irp_create(&fa);
    GXP_WIFI_REQ req;
    GXP_WIFI_SEND_REPLY srep;
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_JOIN;
    req.x = 0; req.y = 1;
    req.text_len = (ULONG)strlen(secret);
    memcpy(req.text, secret, req.text_len);
    CHECK("B-WF02", irp_ioctl_ex(&fa, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, sys_after, sizeof(req)) == STATUS_NOT_SUPPORTED &&
                    !mem_contains_ascii(sys_after, sizeof(req), "SynthPass") &&
                    mem_all_zero(sys_after, sizeof(req)),
          "STATUS_NOT_SUPPORTED still wipes passphrase from SystemBuffer");
    (void)irp_cleanup_close(&fa);
    unload_bridge();

    /* Live G9WB full lifecycle */
    kern_reset_defaults();
    wifi_hw_reset(1);
    panel_hw_reset_live(120u);
    CHECK("B-WF01", load_bridge() == STATUS_SUCCESS, "load live G9WB bridge");
    memset(&fa, 0, sizeof(fa));
    memset(&fb, 0, sizeof(fb));
    (void)irp_create(&fa);
    (void)irp_create(&fb);

    /* Malformed JOIN (control byte) on UNCLAIMED slot must wipe passphrase AND NOT hijack b->wifi! */
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_JOIN;
    req.x = 0; req.y = 1;
    req.text_len = 10u;
    memcpy(req.text, "Bad\x01Pass!!", 10u);
    CHECK("B-WF04", irp_ioctl_ex(&fa, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, sys_after, sizeof(req)) == STATUS_INVALID_PARAMETER &&
                    mem_all_zero(sys_after, sizeof(req)),
          "invalid JOIN rejected and wiped without hijacking b->wifi");

    /* Because fa's invalid request did NOT hijack b->wifi, fb can legitimately claim Wi-Fi! */
    GXP_WIFI_BASIC_REPLY brep;
    wifi_init_req(&req, GXP_WIFI_CMD_PROBE);
    CHECK("B-WF04", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &brep, sizeof(brep),
                                 &done, NULL, 0) == STATUS_SUCCESS &&
                    done == sizeof(brep) && brep.pending == 0u,
          "fb claims unclaimed b->wifi after fa's rejected request");

    /* Foreign owner fa sending JOIN with passphrase -> STATUS_SHARING_VIOLATION + passphrase wiped! */
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_JOIN;
    req.x = 0; req.y = 1;
    req.text_len = (ULONG)strlen(secret);
    memcpy(req.text, secret, req.text_len);
    CHECK("B-WF02", irp_ioctl_ex(&fa, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, sys_after, sizeof(req)) == STATUS_SHARING_VIOLATION &&
                    mem_all_zero(sys_after, sizeof(req)),
          "foreign owner rejected with STATUS_SHARING_VIOLATION and passphrase wiped");

    /* Owner fb: SEND(SCAN) -> overlapping SEND busy -> POLL pending -> POLL list */
    g_wifi_hw.pending_polls = 1u;
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_SCAN;
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_SUCCESS && srep.seq == 11u,
          "SEND(SCAN) succeeds");
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_DEVICE_BUSY,
          "overlapping SEND returns STATUS_DEVICE_BUSY");

    static GXP_WIFI_POLL_REPLY prep;
    wifi_init_req(&req, GXP_WIFI_CMD_POLL);
    CHECK("B-WF05", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &prep, sizeof(prep),
                                 &done, NULL, 0) == STATUS_SUCCESS &&
                    done == sizeof(GXP_WIFI_POLL_HEADER) &&
                    prep.hdr.kind == GXP_WIFI_POLL_PENDING && prep.hdr.seq == 11u,
          "non-blocking POLL returns PENDING when hardware busy");
    CHECK("B-WF05", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &prep, sizeof(prep),
                                 &done, NULL, 0) == STATUS_SUCCESS &&
                    done == sizeof(GXP_WIFI_POLL_REPLY) &&
                    prep.hdr.kind == GXP_WIFI_POLL_LIST &&
                    strstr(prep.networks, "LabTestNet") != NULL,
          "POLL returns validated 6420B LIST reply");

    /* Owner fb: SEND(JOIN with synthetic passphrase) -> trailing SystemBuffer wiped! */
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_JOIN;
    req.x = 0; req.y = 1;
    req.text_len = (ULONG)strlen(secret);
    memcpy(req.text, secret, req.text_len);
    CHECK("B-WF02", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, sys_after, sizeof(req)) == STATUS_SUCCESS &&
                    done == sizeof(srep) &&
                    strcmp(g_wifi_hw.last_text, secret) == 0 &&
                    !mem_contains_ascii(sys_after, sizeof(req), "SynthPass") &&
                    mem_all_zero(sys_after + sizeof(srep), sizeof(req) - sizeof(srep)),
          "successful JOIN delivers passphrase to G9WB and wipes SystemBuffer tail");

    /* Corrupt POLL total length & corrupt metadata & CANCEL & bad seq & port offline */
    g_wifi_hw.corrupt_reply_len = 1;
    wifi_init_req(&req, GXP_WIFI_CMD_POLL);
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &prep, sizeof(prep),
                                 &done, NULL, 0) == STATUS_IO_DEVICE_ERROR && done == 0u,
          "POLL rejects corrupt G9WB reply total != 6432");
    g_wifi_hw.corrupt_reply_len = 0;

    g_wifi_hw.corrupt_reply_meta = 1;
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_DISCONNECT;
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_SUCCESS,
          "SEND(DISCONNECT) succeeds");
    wifi_init_req(&req, GXP_WIFI_CMD_POLL);
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &prep, sizeof(prep),
                                 &done, NULL, 0) == STATUS_IO_DEVICE_ERROR && done == 0u,
          "POLL rejects corrupt G9WB reply metadata");
    g_wifi_hw.corrupt_reply_meta = 0;

    g_wifi_hw.force_bad_seq = 1;
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_STATUS;
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_IO_DEVICE_ERROR,
          "SEND rejects seq==0 from G9WB");
    g_wifi_hw.force_bad_seq = 2;
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_IO_DEVICE_ERROR,
          "SEND rejects seq==0xFFFFFFFF from G9WB");
    g_wifi_hw.force_bad_seq = 0;

    /* Explicit CANCEL on pending op */
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_STATUS;
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_SUCCESS,
          "SEND(STATUS) starts pending op for CANCEL");
    wifi_init_req(&req, GXP_WIFI_CMD_CANCEL);
    CHECK("B-WF03", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &brep, sizeof(brep),
                                 &done, NULL, 0) == STATUS_SUCCESS && brep.pending == 0u,
          "CANCEL clears pending G9WB op");

    /* Port offline rejects SEND and wipes passphrase with zero writes */
    g_wifi_hw.present = 0;
    int writes_before = g_wifi_hw.port_writes;
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_JOIN;
    req.x = 0; req.y = 1;
    req.text_len = (ULONG)strlen(secret);
    memcpy(req.text, secret, req.text_len);
    CHECK("B-WF01", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, sys_after, sizeof(req)) == STATUS_DEVICE_NOT_READY &&
                    g_wifi_hw.port_writes == writes_before &&
                    mem_all_zero(sys_after, sizeof(req)),
          "offline G9WB port rejects JOIN with zero writes and wipes passphrase");
    g_wifi_hw.present = 1;

    /* Start another pending op and close fb -> IRP_MJ_CLEANUP aborts G9WB (no extra DISCONNECT) */
    g_wifi_hw.disconnect_sends = 0;
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_STATUS;
    CHECK("B-WF06", irp_ioctl_ex(&fb, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_SUCCESS,
          "SEND(STATUS) pending before cleanup");
    int aborts_before = g_wifi_hw.aborts;
    (void)irp_cleanup_close(&fb);
    CHECK("B-WF06", g_wifi_hw.aborts == aborts_before + 1 && g_wifi_hw.disconnect_sends == 0,
          "owner cleanup aborts pending G9WB without issuing OP_DISCONNECT");

    /* Now fa can claim Wi-Fi cleanly; start pending op and verify unload() calls GxpWifiClose()! */
    wifi_init_req(&req, GXP_WIFI_CMD_SEND);
    req.op = GXP_WIFI_OP_STATUS;
    CHECK("B-AD07", irp_ioctl_ex(&fa, GXP_IOCTL_WIFI, &req, sizeof(req), &srep, sizeof(srep),
                                 &done, NULL, 0) == STATUS_SUCCESS,
          "fa claims Wi-Fi after fb cleanup");
    aborts_before = g_wifi_hw.aborts;
    unload_bridge();
    CHECK("B-AD07", g_wifi_hw.aborts == aborts_before + 1 && g_wifi_hw.bad_port_access == 0,
          "DriverUnload calls GxpWifiClose() aborting pending G9WB op with zero bad ports");
}

static void panel_init_req(GXP_PANEL_STEP_REQ *r, ULONG dir) {
    memset(r, 0, sizeof(*r));
    r->version = GXP_PANEL_ABI_VERSION;
    r->size = (ULONG)sizeof(*r);
    r->direction = dir;
}

static void test_scenario_6_panel_and_cross_service_isolation(void) {
    ++g_scenarios;
    kern_reset_defaults();
    wifi_hw_reset(1);
    panel_hw_reset_absent();
    CHECK("B-PN01", load_bridge() == STATUS_SUCCESS, "load bridge for panel checks");

    FILE_OBJECT fa, fb;
    memset(&fa, 0, sizeof(fa));
    memset(&fb, 0, sizeof(fb));
    (void)irp_create(&fa);
    (void)irp_create(&fb);

    GXP_PANEL_STATUS pst;
    GXP_PANEL_STEP_REQ preq;
    ULONG done = 0;

    /* Absent DXP1 */
    CHECK("B-PN01", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STATUS, NULL, 0, &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    (pst.flags & GXP_PANEL_FLAG_ABSENT) != 0u && (pst.flags & GXP_PANEL_FLAG_LIVE) == 0u,
          "absent DXP1 reports FLAG_ABSENT and not LIVE");
    panel_init_req(&preq, GXP_PANEL_STEP_UP);
    CHECK("B-PN01", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_NO_SUCH_DEVICE &&
                    g_panel_hw.writes_50dc == 0,
          "absent DXP1 refuses step with zero writes");

    /* Torn DXP1 snapshot */
    panel_hw_reset_live(120u);
    g_panel_hw.drop_magic_second_read = 1;
    CHECK("B-PN02", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STATUS, NULL, 0, &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    (pst.flags & GXP_PANEL_FLAG_LIVE) == 0u && pst.refresh_hz == 0u,
          "torn DXP1 snapshot withheld from LIVE");
    CHECK("B-PN02", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_DEVICE_NOT_READY &&
                    g_panel_hw.writes_50dc == 0,
          "torn DXP1 refuses step with zero writes");

    /* Out-of-range Hz / nits */
    panel_hw_reset_live(120u);
    g_panel_hw.rate = 0u;
    CHECK("B-PN02", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_DEVICE_DATA_ERROR &&
                    g_panel_hw.writes_50dc == 0,
          "0 Hz refuses step with zero writes");

    /* Live with nits == 0 (valid unavailable brightness) */
    panel_hw_reset_live(0u);
    CHECK("B-PN02", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STATUS, NULL, 0, &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    (pst.flags & GXP_PANEL_FLAG_LIVE) != 0u &&
                    (pst.flags & GXP_PANEL_FLAG_NITS_VALID) == 0u &&
                    (pst.flags & GXP_PANEL_FLAG_DATA_INVALID) == 0u,
          "nits==0 allowed as valid LIVE without NITS_VALID");

    /* BUSY / FAILURE refuse writes */
    panel_hw_reset_live(150u);
    g_panel_hw.ctl = GXP_PANEL_HW_BUSY;
    CHECK("B-PN03", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_DEVICE_BUSY &&
                    g_panel_hw.writes_50dc == 0,
          "BUSY refuses step with zero writes");
    g_panel_hw.ctl = GXP_PANEL_HW_FAILURE;
    CHECK("B-PN03", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_IO_DEVICE_ERROR &&
                    g_panel_hw.writes_50dc == 0,
          "FAILURE refuses step with zero writes");

    /* Invalid direction must NOT hijack unclaimed b->panel */
    panel_hw_reset_live(150u);
    panel_init_req(&preq, 3u);
    CHECK("B-PN04", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_INVALID_PARAMETER &&
                    g_panel_hw.writes_50dc == 0,
          "invalid direction rejected with zero writes");

    /* Independent ownership: fb owns panel step, fa owns Wi-Fi! */
    panel_init_req(&preq, GXP_PANEL_STEP_UP);
    CHECK("B-PN04", irp_ioctl_ex(&fb, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    pst.brightness_nits == 175u && g_panel_hw.writes_50dc == 1 && g_panel_hw.last_write == 1u,
          "fb claims panel and steps +25 nits");

    GXP_WIFI_REQ wreq;
    GXP_WIFI_BASIC_REPLY wrep;
    wifi_init_req(&wreq, GXP_WIFI_CMD_PROBE);
    CHECK("B-AD08", irp_ioctl_ex(&fa, GXP_IOCTL_WIFI, &wreq, sizeof(wreq), &wrep, sizeof(wrep), &done, NULL, 0) == STATUS_SUCCESS,
          "fa independently owns Wi-Fi while fb owns panel");

    /* Foreign panel step blocked, read-only status allowed */
    CHECK("B-PN04", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_SHARING_VIOLATION &&
                    g_panel_hw.writes_50dc == 1,
          "foreign panel step gets STATUS_SHARING_VIOLATION with zero writes");
    CHECK("B-PN04", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STATUS, NULL, 0, &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    pst.brightness_nits == 175u,
          "read-only PANEL_STATUS works while foreign handle owns panel step");

    /* Closing fb releases panel with ZERO writes and preserves fa's Wi-Fi ownership */
    (void)irp_cleanup_close(&fb);
    CHECK("B-PN05", g_panel_hw.writes_50dc == 1, "panel cleanup issues zero brightness writes");
    CHECK("B-AD08", irp_ioctl_ex(&fa, GXP_IOCTL_WIFI, &wreq, sizeof(wreq), &wrep, sizeof(wrep), &done, NULL, 0) == STATUS_SUCCESS,
          "fa keeps Wi-Fi ownership after fb panel cleanup");

    /* fa can now step panel down */
    panel_init_req(&preq, GXP_PANEL_STEP_DOWN);
    CHECK("B-PN04", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    pst.brightness_nits == 150u && g_panel_hw.last_write == 2u && g_panel_hw.bad_port_access == 0,
          "fa takes panel after fb cleanup and steps -25 nits");

    /* Post-write hardware failure returns STATUS_IO_DEVICE_ERROR */
    g_panel_hw.post_write_failure = 1;
    panel_init_req(&preq, GXP_PANEL_STEP_UP);
    CHECK("B-PN03", irp_ioctl_ex(&fa, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_IO_DEVICE_ERROR &&
                    done == 0u,
          "post-write DXP1 FAILURE returns STATUS_IO_DEVICE_ERROR");

    (void)irp_cleanup_close(&fa);
    unload_bridge();
}

static void test_scenario_7_ctl_e2e_and_diagnostics(void) {
    ++g_scenarios;

    /* B-OS03: Win 8.1 (6.3) reported truthfully via ntdll!RtlGetVersion even when GetVersionExA spoofs 6.2 */
    kern_reset_defaults();
    g_kern.os_minor = 3u; g_kern.os_build = 9600u;
    w32_reset(6u, 3u, 9600u, 0u, VER_NT_WORKSTATION);
    g_w32.gve_minor = 2u; g_w32.gve_build = 9200u; /* unmanifested GetVersionExA lie! */
    int rc = run_ctl(L"probe");
    CHECK("B-OS03", rc == 0 && strstr(g_w32.out_buf, "NT=6.3.9600") != NULL &&
                    strstr(g_w32.out_buf, "bridge=ready abi=1 chip=6031 board=46 offered=07") != NULL &&
                    strstr(g_w32.out_buf, "cleanup=complete") != NULL &&
                    !g_w32.svc_exists && w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0,
          "G7CTL probe on Win8.1 uses RtlGetVersion (6.3.9600), loads real G7.SYS, verifies INFO, cleans up");

    /* B-OS03: Win 10 (10.0.19045) REJECTED even when GetVersionExA spoofs 6.2.9200! */
    w32_reset(10u, 0u, 19045u, 0u, VER_NT_WORKSTATION);
    g_w32.gve_major = 6u; g_w32.gve_minor = 2u; g_w32.gve_build = 9200u;
    rc = run_ctl(L"status");
    CHECK("B-OS03", rc == 1 && strstr(g_w32.out_buf, "unsupported OS") != NULL,
          "Win10 rejected via RtlGetVersion despite GetVersionExA spoofing 6.2.9200");

    /* Server 2008 R2 & non-AMD64 rejected */
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_SERVER);
    CHECK("B-OS02", run_ctl(L"status") == 1 && strstr(g_w32.out_buf, "unsupported OS") != NULL,
          "Server 2008 R2 rejected by G7CTL");
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    g_w32.native_arch = PROCESSOR_ARCHITECTURE_ARM64;
    CHECK("B-OS04", run_ctl(L"status") == 1 && strstr(g_w32.out_buf, "unsupported OS") != NULL,
          "ARM64 architecture rejected by G7CTL");

    /* Fallback to GetVersionExA when RtlGetVersion unavailable (Vista SP2) */
    kern_reset_defaults();
    g_kern.os_minor = 0u; g_kern.os_build = 6002u;
    w32_reset(6u, 0u, 6002u, 2u, VER_NT_WORKSTATION);
    g_w32.has_rtl_get_version = 0;
    CHECK("B-OS03", run_ctl(L"probe") == 0 && strstr(g_w32.out_buf, "NT=6.0.6002 SP2") != NULL,
          "GetVersionExA fallback succeeds on Vista SP2");

    /* B-OS04: Wrong-architecture / NT 5.2 / missing G7.SYS refused before copy or SCM */
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    uint8_t bad_pe[512]; DWORD bad_sz = 0;
    w32_build_fake_pe(bad_pe, &bad_sz, 0x014Cu, 0x010Bu, 1u, 6u, 0u); /* x86 PE32 */
    w32_put_file("D:\\GLASS7\\G7.SYS", bad_pe, bad_sz);
    CHECK("B-OS04", run_ctl(L"probe") == 1 && strstr(g_w32.out_buf, "driver=arch-mismatch") != NULL &&
                    w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0,
          "x86 PE32 G7.SYS rejected with driver=arch-mismatch");
    w32_build_fake_pe(bad_pe, &bad_sz, 0x8664u, 0x020Bu, 1u, 5u, 2u); /* NT 5.2 XP64 */
    w32_put_file("D:\\GLASS7\\G7.SYS", bad_pe, bad_sz);
    CHECK("B-OS04", run_ctl(L"probe") == 1 && strstr(g_w32.out_buf, "driver=arch-mismatch") != NULL,
          "NT 5.2 G7.SYS rejected with driver=arch-mismatch");
    wr32(bad_pe + 0x3C, 0xFFFFFFE0u); /* crafted pe_off integer-overflow attempt */
    w32_put_file("D:\\GLASS7\\G7.SYS", bad_pe, bad_sz);
    CHECK("B-OS04", run_ctl(L"probe") == 1 && strstr(g_w32.out_buf, "driver=arch-mismatch") != NULL,
          "crafted pe_off overflow rejected safely");
    g_w32.files[w32_find_file("D:\\GLASS7\\G7.SYS")].used = 0;
    CHECK("B-OS04", run_ctl(L"probe") == 1 && strstr(g_w32.out_buf, "driver=missing") != NULL,
          "missing G7.SYS rejected with driver=missing");

    /* Generic PC hardware refusal in probe -> exit 3 + cleanup complete */
    kern_reset_defaults();
    g_kern.rom[0x1000] = '!'; /* break AuroraCsm banner */
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    rc = run_ctl(L"probe");
    CHECK("B-CT03", rc == 3 && strstr(g_w32.out_buf, "start=refused error=433") != NULL &&
                    strstr(g_w32.out_buf, "hint=hardware-not-present") != NULL &&
                    strstr(g_w32.out_buf, "cleanup=complete") != NULL &&
                    !g_w32.svc_exists && w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0,
          "generic PC probe refusal exits 3 with full cleanup");

    /* KMCS unsigned rejection (577) -> clear hint, NO signing bypass, full cleanup */
    kern_reset_defaults();
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    g_w32.override_start_err = ERROR_INVALID_IMAGE_HASH;
    rc = run_ctl(L"probe");
    CHECK("B-CT03", rc == 1 && strstr(g_w32.out_buf, "start=refused error=577") != NULL &&
                    strstr(g_w32.out_buf, "hint=kmcs-signature-required") != NULL &&
                    strstr(g_w32.out_buf, "cleanup=complete") != NULL &&
                    !g_w32.svc_exists && w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0,
          "KMCS 577 emits hint=kmcs-signature-required and rolls back cleanly");

    /* UAC non-elevated SCM access denied (5) */
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    g_w32.fail_open_scm_err = ERROR_ACCESS_DENIED;
    rc = run_ctl(L"probe");
    CHECK("B-CT03", rc == 1 && strstr(g_w32.out_buf, "scm=unavailable error=5") != NULL &&
                    strstr(g_w32.out_buf, "hint=elevate-administrator") != NULL,
          "UAC SCM error=5 emits hint=elevate-administrator");

    /* Pre-existing file collision refused without overwriting */
    kern_reset_defaults();
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    uint8_t foreign_bytes[16] = { 1, 2, 3, 4 };
    w32_put_file("C:\\Windows\\System32\\drivers\\G7.SYS", foreign_bytes, 16);
    rc = run_ctl(L"start");
    CHECK("B-CT01", rc == 1 && strstr(g_w32.out_buf, "copy=refused error=80") != NULL &&
                    strstr(g_w32.out_buf, "hint=file-collision") != NULL &&
                    g_w32.files[w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS")].size == 16u,
          "pre-existing G7.SYS refused and preserved intact");

    /* CreateServiceA failure rolls back copied G7.SYS */
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    g_w32.fail_create_svc_err = ERROR_SERVICE_EXISTS;
    rc = run_ctl(L"start");
    CHECK("B-CT02", rc == 1 && strstr(g_w32.out_buf, "create=refused error=1073") != NULL &&
                    strstr(g_w32.out_buf, "hint=service-collision") != NULL &&
                    w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0,
          "CreateServiceA collision removes copied G7.SYS");

    /* Full start -> status -> open-client stop refusal -> close -> stop lifecycle */
    kern_reset_defaults();
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    CHECK("B-CT02", run_ctl(L"start") == 0 && g_w32.svc_running == 1, "G7CTL start succeeds");
    rc = run_ctl(L"status");
    CHECK("B-CT03", rc == 0 && strstr(g_w32.out_buf, "bridge=ready") != NULL &&
                    strstr(g_w32.out_buf, "service=running") != NULL &&
                    strstr(g_w32.out_buf, "service_match=yes") != NULL,
          "G7CTL status reports ready bridge and matching running G7 service");

    /* Hold an open client handle -> stop must refuse cleanup safely */
    HANDLE client = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
    CHECK("B-CT02", client != INVALID_HANDLE_VALUE, "client opened \\\\.\\Glass7");
    CHECK("B-CT02", run_ctl(L"stop") == 1 && strstr(g_w32.out_buf, "cleanup=refused") != NULL &&
                    g_w32.svc_running == 1,
          "G7CTL stop refuses while client holds open handle");
    CloseHandle(client);

    /* Now stop succeeds cleanly */
    CHECK("B-CT02", run_ctl(L"stop") == 0 && strstr(g_w32.out_buf, "cleanup=complete") != NULL &&
                    !g_w32.svc_exists && w32_find_file("C:\\Windows\\System32\\drivers\\G7.SYS") < 0,
          "G7CTL stop removes service and G7.SYS after client closes");

    /* Foreign service named G7 refused by stop */
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    g_w32.svc_exists = 1;
    g_w32.svc_running = 1;
    g_w32.svc_type = SERVICE_KERNEL_DRIVER;
    g_w32.svc_start_type = SERVICE_DEMAND_START;
    strcpy(g_w32.svc_name, "G7");
    strcpy(g_w32.svc_image, "System32\\drivers\\OTHER.SYS");
    strcpy(g_w32.svc_display, "Foreign driver");
    CHECK("B-CT01", run_ctl(L"stop") == 1 && g_w32.svc_exists == 1,
          "G7CTL stop refuses foreign service named G7");

    /* Privacy check & usage exit 2 */
    CHECK("B-CT05", run_ctl(NULL) == 2 && strstr(g_w32.out_buf, "G7CTL status | probe | start | stop") != NULL &&
                    strstr(g_w32.out_buf, "C:\\") == NULL && strstr(g_w32.out_buf, "D:\\") == NULL,
          "usage exits 2 with zero local paths leaked");
}

static const char *g_real_sys_path = NULL;
static const char *g_real_exe_path = NULL;

static void test_scenario_8_real_built_pe_admission(void) {
    if (!g_real_sys_path) return;
    ++g_scenarios;

    FILE *fp = fopen(g_real_sys_path, "rb");
    CHECK("B-OS04", fp != NULL, "opened real built build/x64/G7.SYS");
    if (!fp) return;
    uint8_t sys_hdr[4096];
    size_t n = fread(sys_hdr, 1, sizeof(sys_hdr), fp);
    fclose(fp);
    CHECK("B-OS04", n >= 512u, "read >= 512 bytes of real G7.SYS");

    /* Real built G7.SYS placed in X64\ subdir must be discovered & pass probe */
    kern_reset_defaults();
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    g_w32.files[w32_find_file("D:\\GLASS7\\G7.SYS")].used = 0;
    w32_put_file("D:\\GLASS7\\X64\\G7.SYS", sys_hdr, (DWORD)n);
    int rc = run_ctl(L"probe");
    CHECK("B-OS04", rc == 0 && strstr(g_w32.out_buf, "bridge=ready") != NULL &&
                    strstr(g_w32.out_buf, "cleanup=complete") != NULL,
          "G7CTL accepts real cross-compiled PE32+ G7.SYS from X64\\ subdir");

    if (g_real_exe_path) {
        fp = fopen(g_real_exe_path, "rb");
        if (fp) {
            uint8_t exe_hdr[4096];
            size_t en = fread(exe_hdr, 1, sizeof(exe_hdr), fp);
            fclose(fp);
            w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
            w32_put_file("D:\\GLASS7\\G7.SYS", exe_hdr, (DWORD)en);
            rc = run_ctl(L"probe");
            CHECK("B-OS04", rc == 1 && strstr(g_w32.out_buf, "driver=arch-mismatch") != NULL,
                  "G7CTL rejects CUI PE32+ G7CTL.EXE disguised as G7.SYS");
        }
    }
}

static void test_scenario_9_multiboard_catalog_and_caps(void) {
    ++g_scenarios;
    FILE_OBJECT f;
    GXP_BOARD_CAPS bcaps;
    GXP_PANEL_STATUS pst;
    GXP_PANEL_STEP_REQ preq;
    ULONG done = 0;

    /* 1. Backward-compatible GxpBridgeBoard/GxpPanelBoard admit ONLY J516c (QUALIFIED). */
    CHECK("B-MB01", GxpBridgeBoard(0x6031u, 0x46u) == 1 && GxpPanelBoard(0x6031u, 0x46u) == 1,
          "J516c admitted as qualified bridge and panel board");
    const struct { uint32_t chip, board, fans, ggen, gvar, caps; const char *slug; } exp_boards[] = {
        { 0x8103u, 0x26u, 0u, 13u, 'G', GXP_BOARD_CAP_LAPTOP, "j313"  },
        { 0x6000u, 0x0au, 2u, 13u, 'S', GXP_BOARD_CAP_LAPTOP, "j316s" },
        { 0x8112u, 0x28u, 0u, 14u, 'G', GXP_BOARD_CAP_LAPTOP, "j413"  },
        { 0x6020u, 0x04u, 2u, 14u, 'S', GXP_BOARD_CAP_LAPTOP, "j414s" },
        { 0x6030u, 0x04u, 2u, 15u, 'S', GXP_BOARD_CAP_LAPTOP, "j514s" },
        { 0x8122u, 0x32u, 0u, 15u, 'G', GXP_BOARD_CAP_LAPTOP, "j615"  },
        { 0x6040u, 0x04u, 2u, 16u, 'S', GXP_BOARD_CAP_LAPTOP, "j614s" },
        { 0x6041u, 0x06u, 2u, 16u, 'C', GXP_BOARD_CAP_LAPTOP, "j616c" },
        { 0x8132u, 0x2cu, 0u, 16u, 'G', GXP_BOARD_CAP_LAPTOP, "j713"  },
        { 0x8132u, 0x2au, 1u, 16u, 'G', 0u,                   "j773g" },
        { 0x8142u, 0x24u, 0u, 17u, 'G', GXP_BOARD_CAP_LAPTOP, "j813"  },
        { 0x6050u, 0x08u, 2u, 17u, 'S', GXP_BOARD_CAP_LAPTOP, "j714s" },
        { 0x6050u, 0x0eu, 2u, 17u, 'C', GXP_BOARD_CAP_LAPTOP, "j716c" },
        { 0x8152u, 0x22u, 0u, 18u, 'G', GXP_BOARD_CAP_LAPTOP, "j804"  },
    };
    for (size_t i = 0; i < sizeof(exp_boards) / sizeof(exp_boards[0]); ++i) {
        const GXP_BOARD_DESC *d = GxpLookupBoard(exp_boards[i].chip, exp_boards[i].board);
        CHECK("B-MB01", d != NULL && strcmp(d->slug, exp_boards[i].slug) == 0 &&
                        d->qual == (unsigned long)GXP_QUAL_EXPERIMENTAL &&
                        d->fan_count == exp_boards[i].fans &&
                        d->gpu_gen == exp_boards[i].ggen &&
                        d->gpu_variant == exp_boards[i].gvar &&
                        d->board_caps == exp_boards[i].caps,
              "catalog entry matches verified live ADT tuple");
        CHECK("B-MB02", GxpBridgeBoard(exp_boards[i].chip, exp_boards[i].board) == 0 &&
                        GxpPanelBoard(exp_boards[i].chip, exp_boards[i].board) == 0,
              "backward-compat GxpBridgeBoard/GxpPanelBoard reject experimental boards without opt-in");
    }

    /* 2. J516c qualified admission & GXP_IOCTL_BOARD_CAPS + length/input validation */
    kern_reset_defaults();
    panel_hw_reset_live(150u);
    CHECK("B-MB03", load_bridge() == STATUS_SUCCESS, "J516c loads with fw_flags=0");
    memset(&f, 0, sizeof(f));
    CHECK("B-MB03", irp_create(&f) == STATUS_SUCCESS, "open handle on J516c");
    memset(&bcaps, 0, sizeof(bcaps));
    CHECK("B-MB03", irp_ioctl_ex(&f, GXP_IOCTL_BOARD_CAPS, NULL, 0, &bcaps, sizeof(bcaps), &done, NULL, 0) == STATUS_SUCCESS &&
                    done == 32u && bcaps.version == GXP_VERSION && bcaps.size == 32u &&
                    bcaps.qual == (ULONG)GXP_QUAL_QUALIFIED && bcaps.fan_count == 2u &&
                    bcaps.gpu_gen == 15u && bcaps.gpu_variant == (ULONG)'C' &&
                    bcaps.board_caps == GXP_BOARD_CAP_LAPTOP && bcaps.flags == 0u,
          "GXP_IOCTL_BOARD_CAPS returns exact 32-byte J516c capabilities");
    CHECK("B-MB03", irp_ioctl_ex(&f, GXP_IOCTL_BOARD_CAPS, NULL, 0, &bcaps, 16u, &done, NULL, 0) == STATUS_INFO_LENGTH_MISMATCH,
          "GXP_IOCTL_BOARD_CAPS rejects wrong output size");
    uint8_t dummy_in[16], sys_after[16];
    memset(dummy_in, 0xCC, sizeof(dummy_in));
    CHECK("B-MB03", irp_ioctl_ex(&f, GXP_IOCTL_BOARD_CAPS, dummy_in, sizeof(dummy_in),
                                 &bcaps, sizeof(bcaps), &done, sys_after, sizeof(sys_after)) == STATUS_INVALID_PARAMETER &&
                    mem_all_zero(sys_after, sizeof(sys_after)),
          "GXP_IOCTL_BOARD_CAPS rejects non-zero input and scrubs buffer");
    (void)irp_cleanup_close(&f);
    unload_bridge();

    /* G7CTL probe reports board=j516c qual=qualified fans=2 gpu=G15C */
    kern_reset_defaults();
    w32_reset(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION);
    CHECK("B-MB03", run_ctl(L"probe") == 0 &&
                    strstr(g_w32.out_buf, "board=j516c qual=qualified fans=2 gpu=G15C caps=0f flags=00") != NULL,
          "G7CTL displays J516c board slug, qual, fans, and GPU");

    /* 3. Experimental board REFUSED WITHOUT GXP_FLAG_BRINGUP_OPTIN */
    kern_reset_defaults();
    rom_populate_board(0x8132u, 0x2cu, GXP_CAP_SMC | GXP_CAP_TRACKPAD, 0u, 0); /* j713 M4 MBA */
    CHECK("B-MB04", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "experimental j713 refused without GXP_FLAG_BRINGUP_OPTIN and ROM unmapped");

    kern_reset_defaults();
    rom_populate_board(0x8152u, 0x22u, GXP_CAP_SMC | GXP_CAP_TRACKPAD, 0u, 0); /* j804 M6 MBA */
    CHECK("B-MB04", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "experimental j804 refused without GXP_FLAG_BRINGUP_OPTIN");

    /* 4. Experimental laptop ADMITTED WITH GXP_FLAG_BRINGUP_OPTIN */
    kern_reset_defaults();
    panel_hw_reset_live(200u);
    rom_populate_board(0x8132u, 0x2cu, GXP_CAP_SMC | GXP_CAP_TRACKPAD, GXP_FLAG_BRINGUP_OPTIN, 0);
    CHECK("B-MB05", load_bridge() == STATUS_SUCCESS, "experimental j713 admitted with GXP_FLAG_BRINGUP_OPTIN");
    memset(&f, 0, sizeof(f));
    (void)irp_create(&f);
    memset(&bcaps, 0, sizeof(bcaps));
    CHECK("B-MB05", irp_ioctl_ex(&f, GXP_IOCTL_BOARD_CAPS, NULL, 0, &bcaps, sizeof(bcaps), &done, NULL, 0) == STATUS_SUCCESS &&
                    done == 32u && bcaps.qual == (ULONG)GXP_QUAL_EXPERIMENTAL &&
                    bcaps.fan_count == 0u && bcaps.gpu_gen == 16u && bcaps.gpu_variant == (ULONG)'G' &&
                    bcaps.board_caps == GXP_BOARD_CAP_LAPTOP && bcaps.flags == GXP_FLAG_BRINGUP_OPTIN,
          "j713 GXP_IOCTL_BOARD_CAPS reports experimental fanless M4 laptop");
    CHECK("B-MB05", irp_ioctl_ex(&f, GXP_IOCTL_PANEL_STATUS, NULL, 0, &pst, sizeof(pst), &done, NULL, 0) == STATUS_SUCCESS &&
                    (pst.flags & GXP_PANEL_FLAG_LIVE) != 0u,
          "experimental laptop with panel cap serves GXP_IOCTL_PANEL_STATUS");
    (void)irp_cleanup_close(&f);
    unload_bridge();

    /* G7CTL probe succeeds on experimental j713 with opt-in */
    kern_reset_defaults();
    rom_populate_board(0x8132u, 0x2cu, GXP_CAP_SMC | GXP_CAP_TRACKPAD, GXP_FLAG_BRINGUP_OPTIN, 0);
    w32_reset(6u, 3u, 9600u, 0u, VER_NT_WORKSTATION);
    CHECK("B-MB05", run_ctl(L"probe") == 0 &&
                    strstr(g_w32.out_buf, "board=j713 qual=experimental fans=0 gpu=G16G caps=0f flags=01") != NULL,
          "G7CTL probe admits experimental j713 with opt-in and prints metadata");

    /* 5. Desktop board (j773g Mac mini M4, no panel cap) refuses panel IOCTLs */
    kern_reset_defaults();
    panel_hw_reset_live(150u);
    rom_populate_board(0x8132u, 0x2au, GXP_CAP_SMC, 0u, 0);
    CHECK("B-MB06", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "desktop j773g refused without opt-in");
    kern_reset_defaults();
    panel_hw_reset_live(150u);
    rom_populate_board(0x8132u, 0x2au, GXP_CAP_SMC, GXP_FLAG_BRINGUP_OPTIN, 0);
    CHECK("B-MB06", load_bridge() == STATUS_SUCCESS, "desktop j773g admitted with opt-in");
    memset(&f, 0, sizeof(f));
    (void)irp_create(&f);
    memset(&bcaps, 0, sizeof(bcaps));
    CHECK("B-MB06", irp_ioctl_ex(&f, GXP_IOCTL_BOARD_CAPS, NULL, 0, &bcaps, sizeof(bcaps), &done, NULL, 0) == STATUS_SUCCESS &&
                    bcaps.qual == (ULONG)GXP_QUAL_EXPERIMENTAL && bcaps.fan_count == 1u &&
                    bcaps.gpu_gen == 16u && bcaps.gpu_variant == (ULONG)'G' &&
                    bcaps.board_caps == 0u && bcaps.flags == GXP_FLAG_BRINGUP_OPTIN,
          "desktop j773g reports 1 fan and zero laptop caps");
    CHECK("B-MB06", irp_ioctl_ex(&f, GXP_IOCTL_PANEL_STATUS, NULL, 0, &pst, sizeof(pst), &done, NULL, 0) == STATUS_NOT_SUPPORTED,
          "desktop board without panel cap refuses GXP_IOCTL_PANEL_STATUS");
    panel_init_req(&preq, GXP_PANEL_STEP_UP);
    CHECK("B-MB06", irp_ioctl_ex(&f, GXP_IOCTL_PANEL_STEP, &preq, sizeof(preq), &pst, sizeof(pst), &done, NULL, 0) == STATUS_NOT_SUPPORTED &&
                    g_panel_hw.writes_50dc == 0,
          "desktop board without panel cap refuses GXP_IOCTL_PANEL_STEP with zero port writes");
    (void)irp_cleanup_close(&f);
    unload_bridge();

    /* 6. Unknown board REFUSED EVEN WITH GXP_FLAG_BRINGUP_OPTIN */
    kern_reset_defaults();
    rom_populate_board(0x6031u, 0x99u, GXP_CAP_SMC, GXP_FLAG_BRINGUP_OPTIN, 0);
    CHECK("B-MB07", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "unknown board on known chip refused even with GXP_FLAG_BRINGUP_OPTIN");
    kern_reset_defaults();
    rom_populate_board(0x9999u, 0x01u, GXP_CAP_SMC, GXP_FLAG_BRINGUP_OPTIN, 0);
    CHECK("B-MB07", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "completely unknown chip/board refused even with GXP_FLAG_BRINGUP_OPTIN");

    /* 7. Unknown fields[6] flag bits always rejected */
    kern_reset_defaults();
    rom_populate_board(0x6031u, 0x46u, GXP_CAP_SMC, 0x02u, 0);
    CHECK("B-MB08", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "unknown fields[6] bit rejected on J516c");
    kern_reset_defaults();
    rom_populate_board(0x8132u, 0x2cu, GXP_CAP_SMC, GXP_FLAG_BRINGUP_OPTIN | 0x02u, 0);
    CHECK("B-MB08", load_bridge() == STATUS_NO_SUCH_DEVICE && g_kern.mm_mapped == 0,
          "unknown fields[6] bit rejected on experimental board");
}

int main(int argc, char **argv) {
    const char *report_path = NULL;
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--report") == 0) report_path = argv[++i];
        else if (strcmp(argv[i], "--sys-path") == 0) g_real_sys_path = argv[++i];
        else if (strcmp(argv[i], "--exe-path") == 0) g_real_exe_path = argv[++i];
    }

    test_scenario_1_kernel_os_matrix();
    test_scenario_2_hw_admission_and_rollback();
    test_scenario_3_access_irql_and_no_gpu();
    test_scenario_4_smc_and_trackpad();
    test_scenario_5_wifi_and_credential_clearing();
    test_scenario_6_panel_and_cross_service_isolation();
    test_scenario_7_ctl_e2e_and_diagnostics();
    test_scenario_8_real_built_pe_admission();
    test_scenario_9_multiboard_catalog_and_caps();

    if (report_path) {
        FILE *fp = fopen(report_path, "wb");
        if (!fp) {
            fprintf(stderr, "ERROR: unable to open report path %s\n", report_path);
            return 2;
        }
        fprintf(fp,
                "{\n"
                "  \"component\": \"Glass7/drivers/bridge\",\n"
                "  \"mode\": \"host_emulated_e2e\",\n"
                "  \"modules_exercised_verbatim\": [\n"
                "    \"drivers/bridge/bridge.c\",\n"
                "    \"drivers/bridge/wifi_kernel.c\",\n"
                "    \"drivers/bridge/panel_kernel.c\",\n"
                "    \"drivers/bridge/ctl.c\",\n"
                "    \"include/gxp.h\",\n"
                "    \"include/gxp_boards.h\",\n"
                "    \"include/gxp_boards_gen.inc\",\n"
                "    \"include/gxp_os.h\"\n"
                "  ],\n"
                "  \"scenarios\": %d,\n"
                "  \"checks\": %d,\n"
                "  \"failures\": %d,\n"
                "  \"status\": \"%s\",\n"
                "  \"qualification_note\": \"Host-emulated verification only; no signing, no driver loading, no physical J516c hardware.\"\n"
                "}\n",
                g_scenarios, g_checks, g_failures, g_failures == 0 ? "PASS" : "FAIL");
        fclose(fp);
    }

    printf("Glass7 bridge host E2E: scenarios=%d checks=%d failures=%d status=%s\n",
           g_scenarios, g_checks, g_failures, g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
