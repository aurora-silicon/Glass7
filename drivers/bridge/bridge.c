/* Unified Glass7 AMD64 kernel bridge for Windows Vista / 7 / 8.1
 * (NT 6.0-6.3 AMD64 Workstation, device \\.\Glass7, service G7).
 * Adapted from GlassXP (Acelogic) for Glass7.
 *
 * Security & scope contract:
 * - Only firmware owns real hardware. No raw user port/memory access and no
 *   arbitrary code paths.
 * - Tight scope: mediates AuroraCsm GXP1 identity, read-only G9SM SMC,
 *   read-only G9TP trackpad, G9WB Wi-Fi control, and DXP1 DCP panel control.
 *   Zero graphics dependencies; GXP_IOCTL_GPU returns STATUS_NOT_SUPPORTED and
 *   GXP_CAP_GPU is masked off from GXP_INFO.capabilities.
 * - All IOCTL payloads are fixed-size 32-bit METHOD_BUFFERED structs so both
 *   native AMD64 and 32-bit WOW64 clients share one binary ABI.
 */
#include <ddk/ntifs.h>
#include "../../include/gxp.h"
#include "../../include/gxp_boards.h"
#include "wifi_kernel.h"
#include "panel_kernel.h"

#ifndef VER_NT_WORKSTATION
#define VER_NT_WORKSTATION 1u
#endif

#if !defined(G7_BRIDGE_HOST_TEST)
#ifndef _AMD64_
#error "Glass7 AMD64 kernel builds must define _AMD64_=1 so ddk/wdm.h aligns IO_STACK_LOCATION"
#endif
typedef char g7_chk_iosl_size[(sizeof(IO_STACK_LOCATION) == 72u) ? 1 : -1];
typedef char g7_chk_iosl_outlen[(__builtin_offsetof(IO_STACK_LOCATION, Parameters.DeviceIoControl.OutputBufferLength) == 8u) ? 1 : -1];
typedef char g7_chk_iosl_inlen[(__builtin_offsetof(IO_STACK_LOCATION, Parameters.DeviceIoControl.InputBufferLength) == 16u) ? 1 : -1];
typedef char g7_chk_iosl_ioctl[(__builtin_offsetof(IO_STACK_LOCATION, Parameters.DeviceIoControl.IoControlCode) == 24u) ? 1 : -1];
typedef char g7_chk_iosl_dev[(__builtin_offsetof(IO_STACK_LOCATION, DeviceObject) == 40u) ? 1 : -1];
typedef char g7_chk_iosl_file[(__builtin_offsetof(IO_STACK_LOCATION, FileObject) == 48u) ? 1 : -1];
#endif

#define GXP_BIOS_START       0x000fd000u
#define GXP_BIOS_SIZE        0x2000u
#define GXP_BANNER           0x1000u
#define GXP_DESCRIPTOR       0x0080u
#define GXP_WIFI_BIOS_OFFSET 0x0070u
#define GXP_WIFI_BIOS_MAGIC  0x42573947u
#define GXP_KNOWN_CAPS       (GXP_CAP_SMC | GXP_CAP_TRACKPAD | GXP_CAP_WIFI | GXP_CAP_GPU)
#define GXP_SERVED_CAPS      (GXP_CAP_SMC | GXP_CAP_TRACKPAD | GXP_CAP_WIFI)
#define G7_LINK              L"\\DosDevices\\Glass7"
#define G7_DEVICE            L"\\Device\\Glass7"

typedef struct {
    volatile UCHAR *rom;
    GXP_INFO info;
    GXP_BOARD_CAPS caps;
    KMUTEX lock;
    PFILE_OBJECT wifi, panel;
} BRIDGE;

static VOID g7_secure_zero(PVOID ptr, ULONG len) {
    volatile UCHAR *p = (volatile UCHAR *)ptr;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

static VOID g7_copy_bytes(PVOID dst, const VOID *src, ULONG len) {
    UCHAR *d = (UCHAR *)dst;
    const UCHAR *s = (const UCHAR *)src;
    while (len > 0u) {
        *d++ = *s++;
        --len;
    }
}

static VOID g7_compiler_barrier(VOID) {
    __asm__ __volatile__("" ::: "memory");
}

static ULONG word(volatile UCHAR *p) {
    /* All fields read here are naturally 4-byte aligned in the ROM window. */
    return *(volatile ULONG *)p;
}

static BOOLEAN supported_nt6_version(const RTL_OSVERSIONINFOEXW *ver) {
    if (ver->dwMajorVersion != 6u || ver->wProductType != VER_NT_WORKSTATION)
        return FALSE;
    if (ver->dwMinorVersion == 0u)
        return (ver->dwBuildNumber >= 6000u && ver->dwBuildNumber < 7000u) ? TRUE : FALSE;
    if (ver->dwMinorVersion == 1u)
        return (ver->dwBuildNumber >= 7600u && ver->dwBuildNumber < 8000u) ? TRUE : FALSE;
    if (ver->dwMinorVersion == 2u)
        return (ver->dwBuildNumber >= 9200u && ver->dwBuildNumber < 9600u) ? TRUE : FALSE;
    if (ver->dwMinorVersion == 3u)
        return (ver->dwBuildNumber >= 9600u && ver->dwBuildNumber < 10000u) ? TRUE : FALSE;
    return FALSE;
}

static BOOLEAN identify(volatile UCHAR *rom, GXP_INFO *info, GXP_BOARD_CAPS *caps) {
    static const char banner[] = "Aurora CSM Legacy BIOS v1.0";
    const GXP_BOARD_DESC *bd;
    ULONG fields[8], sum = 0;
    for (ULONG i = 0; i < sizeof banner; ++i)
        if (rom[GXP_BANNER + i] != (UCHAR)banner[i]) return FALSE;
    for (ULONG i = 0; i < 8; ++i) {
        fields[i] = word(rom + GXP_DESCRIPTOR + 4 * i);
        sum += fields[i];
    }
    if (sum || fields[0] != 0x31505847u || fields[1] != GXP_VERSION ||
        fields[2] != sizeof fields ||
        (fields[6] & ~GXP_FLAG_BRINGUP_OPTIN) != 0u ||
        !GxpBridgeBoardEx(fields[3], fields[4], fields[6]) ||
        !fields[5] || (fields[5] & ~GXP_KNOWN_CAPS)) return FALSE;
    bd = GxpLookupBoard(fields[3], fields[4]);
    if (!bd) return FALSE;
    info->version = fields[1];
    info->size = (ULONG)sizeof *info;
    info->chip = fields[3];
    info->board = fields[4];
    /* Mask off GXP_CAP_GPU: Glass7 bridge deliberately omits graphics paths. */
    info->capabilities = fields[5] & GXP_SERVED_CAPS;
    caps->version = GXP_VERSION;
    caps->size = (ULONG)sizeof *caps;
    caps->qual = (ULONG)bd->qual;
    caps->fan_count = (ULONG)bd->fan_count;
    caps->gpu_gen = (ULONG)bd->gpu_gen;
    caps->gpu_variant = (ULONG)bd->gpu_variant;
    caps->board_caps = (ULONG)bd->board_caps;
    caps->flags = fields[6];
    return TRUE;
}

static NTSTATUS snapshot(BRIDGE *b, BOOLEAN power, PVOID buffer, ULONG n, PULONG done) {
    ULONG data[8], len = power ? 32u : 16u;
    volatile UCHAR *src = b->rom + (power ? 0u : 0x40u);
    if (!(b->info.capabilities & (power ? GXP_CAP_SMC : GXP_CAP_TRACKPAD)))
        return STATUS_NOT_SUPPORTED;
    if (n != len) return STATUS_INFO_LENGTH_MISMATCH;
    for (ULONG t = 0; t < 8; ++t) {
        ULONG seq = word(src + 8);
        if (power && (!seq || (seq & 1u))) continue;
        g7_compiler_barrier();
        for (ULONG i = 0; i < len / 4; ++i) data[i] = word(src + 4 * i);
        g7_compiler_barrier();
        if (seq != data[2] || seq != word(src + 8) || data[1] != word(src + 4)) continue;
        if (power) {
            if (data[0] != 0x4d533947u || (data[1] & 0xfc00ffffu) != 0x2001u ||
                data[7]) return STATUS_DEVICE_DATA_ERROR;
        } else if (data[0] != 0x50543947u || (data[1] & 0xfffeffffu) != 0x1001u ||
                   data[3]) return STATUS_DEVICE_DATA_ERROR;
        g7_copy_bytes(buffer, data, len);
        *done = len;
        return STATUS_SUCCESS;
    }
    return STATUS_DEVICE_NOT_READY;
}

static NTSTATUS control(BRIDGE *b, PIO_STACK_LOCATION s, PVOID buf, PULONG done) {
    ULONG in = s->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out = s->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG code = s->Parameters.DeviceIoControl.IoControlCode;
    PFILE_OBJECT file = s->FileObject;
    if (file->FsContext != b || (in && !buf) || (out && !buf)) return STATUS_INVALID_PARAMETER;

    if (code == GXP_IOCTL_GPU) {
        if (in) g7_secure_zero(buf, in);
        return STATUS_NOT_SUPPORTED;
    }
    if (code == GXP_IOCTL_WIFI) {
        NTSTATUS status;
        if (!(b->info.capabilities & GXP_CAP_WIFI) ||
            word(b->rom + GXP_WIFI_BIOS_OFFSET) != GXP_WIFI_BIOS_MAGIC)
            status = STATUS_NOT_SUPPORTED;
        else if (b->wifi && b->wifi != file)
            status = STATUS_SHARING_VIOLATION;
        else {
            status = GxpWifi(buf, in, out, done);
            if (NT_SUCCESS(status)) b->wifi = file;
        }
        /* METHOD_BUFFERED aliases the input and output. Keep only the reply. */
        ULONG keep = (NT_SUCCESS(status) && *done <= out) ? *done : 0u;
        if (in > keep) g7_secure_zero((PUCHAR)buf + keep, in - keep);
        return status;
    }
    if (code == GXP_IOCTL_PANEL_STEP) {
        NTSTATUS status;
        if (!GxpPanelBoardEx(b->info.chip, b->info.board, b->caps.flags))
            status = STATUS_NOT_SUPPORTED;
        else if (b->panel && b->panel != file)
            status = STATUS_SHARING_VIOLATION;
        else {
            status = GxpPanelStep(buf, in, out, done);
            if (NT_SUCCESS(status)) b->panel = file;
        }
        /* METHOD_BUFFERED aliases the input and output. Keep only the reply. */
        ULONG keep = (NT_SUCCESS(status) && *done <= out) ? *done : 0u;
        if (in > keep) g7_secure_zero((PUCHAR)buf + keep, in - keep);
        return status;
    }
    if (in) {
        g7_secure_zero(buf, in);
        return STATUS_INVALID_PARAMETER;
    }
    if (code == GXP_IOCTL_INFO) {
        if (out != (ULONG)sizeof b->info) return STATUS_INFO_LENGTH_MISMATCH;
        g7_copy_bytes(buf, &b->info, out);
        *done = out;
        return STATUS_SUCCESS;
    }
    if (code == GXP_IOCTL_BOARD_CAPS) {
        if (out != (ULONG)sizeof b->caps) return STATUS_INFO_LENGTH_MISMATCH;
        g7_copy_bytes(buf, &b->caps, out);
        *done = out;
        return STATUS_SUCCESS;
    }
    if (code == GXP_IOCTL_PANEL_STATUS) {
        if (!GxpPanelBoardEx(b->info.chip, b->info.board, b->caps.flags))
            return STATUS_NOT_SUPPORTED;
        return GxpPanelStatus(buf, out, done);
    }
    if (code == GXP_IOCTL_SMC || code == GXP_IOCTL_TRACKPAD)
        return snapshot(b, code == GXP_IOCTL_SMC, buf, out, done);
    return STATUS_INVALID_DEVICE_REQUEST;
}

static BOOLEAN administrator(void) {
    SECURITY_SUBJECT_CONTEXT context;
    PACCESS_TOKEN token;
    BOOLEAN admin = FALSE;
    SeCaptureSubjectContext(&context);
    token = SeQuerySubjectContextToken(&context);
    if (token != NULL)
        admin = SeTokenIsAdmin(token);
    SeReleaseSubjectContext(&context);
    return admin;
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT dev, PIRP irp) {
    BRIDGE *b = (BRIDGE *)dev->DeviceExtension;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT file = s->FileObject;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG bytes = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto finish;
    }
    if (!file) {
        status = STATUS_INVALID_PARAMETER;
        goto finish;
    }
    if (s->MajorFunction == IRP_MJ_CREATE) {
        if (file->FileName.Length || file->RelatedFileObject || !administrator())
            status = STATUS_ACCESS_DENIED;
        else {
            file->FsContext = b;
            status = STATUS_SUCCESS;
        }
    } else if (s->MajorFunction == IRP_MJ_CLOSE) {
        status = STATUS_SUCCESS;
    } else if (s->MajorFunction == IRP_MJ_DEVICE_CONTROL || s->MajorFunction == IRP_MJ_CLEANUP) {
        status = KeWaitForSingleObject(&b->lock, Executive, KernelMode, FALSE, NULL);
        if (status != STATUS_SUCCESS) goto finish;
        if (s->MajorFunction == IRP_MJ_CLEANUP) {
            file->FsContext = NULL;
            if (b->wifi == file) { GxpWifiClose(); b->wifi = NULL; }
            if (b->panel == file) { GxpPanelClose(); b->panel = NULL; }
        } else {
            status = control(b, s, irp->AssociatedIrp.SystemBuffer, &bytes);
            if (bytes > s->Parameters.DeviceIoControl.OutputBufferLength) {
                status = STATUS_INTERNAL_ERROR;
                bytes = 0;
            }
        }
        KeReleaseMutex(&b->lock, FALSE);
    }
finish:
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = NT_SUCCESS(status) ? bytes : 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static VOID NTAPI unload(PDRIVER_OBJECT driver) {
    UNICODE_STRING link = RTL_CONSTANT_STRING(G7_LINK);
    PDEVICE_OBJECT dev = driver->DeviceObject;
    IoDeleteSymbolicLink(&link);
    GxpWifiClose();
    GxpPanelClose();
    if (dev != NULL) {
        BRIDGE *b = (BRIDGE *)dev->DeviceExtension;
        if (b->rom != NULL)
            MmUnmapIoSpace((PVOID)b->rom, GXP_BIOS_SIZE);
        g7_secure_zero(b, (ULONG)sizeof(*b));
        IoDeleteDevice(dev);
    }
}

#if !defined(G7_BRIDGE_HOST_TEST)
/* Emit a genuine DIR64 base relocation entry on pure RIP-relative PE32+ images. */
static const PVOID g_G7BridgeRelocAnchor __attribute__((used)) = (PVOID)(ULONG_PTR)dispatch;
#endif

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry) {
    UNICODE_STRING name = RTL_CONSTANT_STRING(G7_DEVICE);
    UNICODE_STRING link = RTL_CONSTANT_STRING(G7_LINK);
    RTL_OSVERSIONINFOEXW ver;
    PHYSICAL_ADDRESS address;
    GXP_INFO info;
    GXP_BOARD_CAPS caps;
    PDEVICE_OBJECT dev = NULL;
    BRIDGE *b;
    NTSTATUS status;
    (void)registry;

    g7_secure_zero(&ver, (ULONG)sizeof ver);
    ver.dwOSVersionInfoSize = (ULONG)sizeof ver;
    if (!NT_SUCCESS(RtlGetVersion((PRTL_OSVERSIONINFOW)&ver)) ||
        !supported_nt6_version(&ver))
        return STATUS_NOT_SUPPORTED;

    address.QuadPart = GXP_BIOS_START;
    volatile UCHAR *rom = (volatile UCHAR *)MmMapIoSpace(address, GXP_BIOS_SIZE, MmNonCached);
    if (!rom) return STATUS_INSUFFICIENT_RESOURCES;
    if (!identify(rom, &info, &caps)) {
        MmUnmapIoSpace((PVOID)rom, GXP_BIOS_SIZE);
        return STATUS_NO_SUCH_DEVICE;
    }

    GxpWifiClose();
    GxpPanelClose();

    status = IoCreateDevice(driver, sizeof(BRIDGE), &name, FILE_DEVICE_UNKNOWN,
                            FILE_DEVICE_SECURE_OPEN, FALSE, &dev);
    if (!NT_SUCCESS(status)) goto unmap;
    b = (BRIDGE *)dev->DeviceExtension;
    g7_secure_zero(b, (ULONG)sizeof(*b));
    b->rom = rom;
    b->info = info;
    b->caps = caps;
    KeInitializeMutex(&b->lock, 0);
    driver->MajorFunction[IRP_MJ_CREATE] = dispatch;
    driver->MajorFunction[IRP_MJ_CLEANUP] = dispatch;
    driver->MajorFunction[IRP_MJ_CLOSE] = dispatch;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch;
    driver->DriverUnload = unload;
    status = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(status)) {
        g7_secure_zero(b, (ULONG)sizeof(*b));
        IoDeleteDevice(dev);
        goto unmap;
    }
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
unmap:
    MmUnmapIoSpace((PVOID)rom, GXP_BIOS_SIZE);
    return status;
}
