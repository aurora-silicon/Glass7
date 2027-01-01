/* Experimental Glass7 Win7 display miniport. Private test images only.
 * The Windows adapter owns one display source and one always-connected target.
 * This is a software implementation. DISPI controls the real guest scanout.
 */
#include <ntddk.h>
#include <dispmprt.h>
#ifdef G7_LAB_TRIANGLE
#include "triangle.h"
#include "render_cmd.h"
#endif

// GPU offsets in this interval are backed by VidMm-locked guest pages, never
// by guest physical addresses supplied by a command stream. Increasing
// the mapping limit allocates a larger pointer table, not dedicated VRAM.
// BAR0 is still 16 MiB. VidMm supplies pages as needed.
#define APERTURE_BASE 0x10000000u
#define APERTURE_BYTES (128u * 1024 * 1024)
#define APERTURE_PAGES (APERTURE_BYTES / PAGE_SIZE)

typedef struct {
    DXGKRNL_INTERFACE k;
    PHYSICAL_ADDRESS base;
    ULONG bytes;
    USHORT *regs;
    UINT offset;
    BOOLEAN mode, visible, irq;
    volatile UINT completed;
#ifdef G7_LAB_TRIANGLE
    volatile UINT vsync_addr;
    volatile LONG triLock;
    HANDLE triOwner[G7_TRI_SLOTS];
    UINT triFence[G7_TRI_SLOTS];
    D3DDDI_GAMMA_RAMP_RGB256x3x16 gamma;
    BOOLEAN has_gamma;
#endif
    PUCHAR fb;
    PUCHAR aperture[APERTURE_PAGES];
} ADAPTER;
static void trace(const char *s, ULONG value) {
#ifdef G7_QEMU_TRACE
#define dbgout(b) __asm__ volatile("outb %0,$0xe9" ::"a"((unsigned char)(b)))
    while (*s)
        dbgout(*s++);
    dbgout(' ');
    for (int n = 28; n >= 0; n -= 4)
        dbgout("0123456789abcdef"[(value >> n) & 15]);
    dbgout('\n');
#undef dbgout
#else
    (void)s;
    (void)value;
#endif
}
static NTSTATUS G7AddDevice(IN_CONST_PDEVICE_OBJECT p, OUT_PPVOID context) {
    ADAPTER *a = ExAllocatePoolWithTag(NonPagedPool, sizeof(*a), 'dW7G');
    trace("AddDevice", 0);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    *context = a;
    return STATUS_SUCCESS;
}
static NTSTATUS G7StartDevice(IN_CONST_PVOID ctx, IN_PDXGK_START_INFO start,
                              IN_PDXGKRNL_INTERFACE k, OUT_PULONG sources, OUT_PULONG children) {
    ADAPTER *a = ctx;
    DXGK_DEVICE_INFO info = {0};
    NTSTATUS status;
    PHYSICAL_ADDRESS regs = {0};
    trace("StartDevice", k->Version);
    a->k = *k;
    status = k->DxgkCbGetDeviceInformation(k->DeviceHandle, &info);
    if (!NT_SUCCESS(status))
        return status;
    if (!info.TranslatedResourceList)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG i = 0; i < info.TranslatedResourceList->Count; i++) {
        PCM_PARTIAL_RESOURCE_LIST list = &info.TranslatedResourceList->List[i].PartialResourceList;
        for (ULONG j = 0; j < list->Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[j];
            if (d->Type != CmResourceTypeMemory)
                continue;
            trace("bar", d->u.Memory.Start.LowPart);
            trace("size", d->u.Memory.Length);
            if (d->u.Memory.Length == (16 << 20)) {
                a->base = d->u.Memory.Start;
                a->bytes = d->u.Memory.Length;
            }
            if (d->u.Memory.Length == 4096)
                regs = d->u.Memory.Start;
        }
    }
    if (!a->base.QuadPart || !regs.QuadPart)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    a->regs = MmMapIoSpace(regs, 4096, MmNonCached);
    if (!a->regs)
        return STATUS_INSUFFICIENT_RESOURCES;
    USHORT id = READ_REGISTER_USHORT(a->regs + 0x280);
    trace("dispi", id);
    if (id < 0xb0c0 || id > 0xb0c5) {
        MmUnmapIoSpace(a->regs, 4096);
        a->regs = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    a->fb = MmMapIoSpace(a->base, a->bytes, MmWriteCombined);
    if (!a->fb) {
        MmUnmapIoSpace(a->regs, 4096);
        a->regs = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
    a->irq = READ_REGISTER_ULONG(io) == 0x47375731u;
    if (a->irq) {
        WRITE_REGISTER_ULONG(io + 1, 3);
        WRITE_REGISTER_ULONG(io + 2, 1);
    }
    trace("doorbell", a->irq);
    *sources = 1;
    *children = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS G7StopDevice(IN_CONST_PVOID ctx) {
    ADAPTER *a = ctx;
    trace("StopDevice", 0);
    if (a->irq && a->regs) {
        volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
        WRITE_REGISTER_ULONG(io + 2, 0);
        WRITE_REGISTER_ULONG(io + 1, 3);
    }
    a->irq = FALSE;
#ifdef G7_LAB_TRIANGLE
    a->vsync_addr = 0;
    a->has_gamma = FALSE;
    RtlZeroMemory(&a->gamma, sizeof(a->gamma));
#endif
    if (a->fb)
        MmUnmapIoSpace(a->fb, a->bytes);
    a->fb = NULL;
    if (a->regs)
        MmUnmapIoSpace(a->regs, 4096);
    a->regs = NULL;
    return STATUS_SUCCESS;
}
static NTSTATUS G7RemoveDevice(IN_CONST_PVOID ctx) {
    trace("RemoveDevice", 0);
    G7StopDevice(ctx);
    ExFreePoolWithTag(ctx, 'dW7G');
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryChildRelations(IN_CONST_PVOID ctx, PDXGK_CHILD_DESCRIPTOR desc, ULONG size) {
    trace("ChildRelations", size);
    if (size < sizeof(*desc) * 2)
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(desc, size);
    desc->ChildDeviceType = TypeVideoOutput;
    desc->ChildUid = 0;
    desc->ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    desc->ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    desc->ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryChildStatus(IN_CONST_PVOID ctx, INOUT_PDXGK_CHILD_STATUS child,
                                   IN_BOOLEAN nd) {
    trace("ChildStatus", child->Type);
    if (child->ChildUid != 0 || child->Type != StatusConnection)
        return STATUS_NOT_SUPPORTED;
    child->HotPlug.Connected = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryDeviceDescriptor(IN_CONST_PVOID ctx, IN_ULONG uid,
                                        INOUT_PDXGK_DEVICE_DESCRIPTOR desc) {
    trace("Descriptor", uid);
    return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
}
static NTSTATUS G7SetPowerState(IN_CONST_PVOID ctx, IN_ULONG uid, IN_DEVICE_POWER_STATE state,
                                IN_POWER_ACTION action) {
    trace("Power", state);
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryAdapterInfo(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_QUERYADAPTERINFO q) {
    ADAPTER *a = ctx;
    trace("AdapterInfo", q->Type);
    trace("bytes", q->OutputDataSize);
    if (!q->pOutputData)
        return STATUS_INVALID_PARAMETER;
    if (q->Type == DXGKQAITYPE_DRIVERCAPS) {
        DXGK_DRIVERCAPS *caps = q->pOutputData;
        if (q->OutputDataSize < sizeof(*caps))
            return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(caps, sizeof(*caps));
        caps->HighestAcceptableAddress.QuadPart = 0xffffffff;
        caps->MaxAllocationListSlotId = 255;
        caps->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
        caps->SchedulingCaps.MultiEngineAware = 1;
        caps->ApertureSegmentCommitLimit = APERTURE_BYTES;
        caps->PresentationCaps.SupportKernelModeCommandBuffer = 1;
        caps->PresentationCaps.NoSameBitmapOverlappedBitBlt = 1;
        caps->PresentationCaps.NoSameBitmapAlphaBlend = 1;
        caps->PresentationCaps.NoSameBitmapStretchBlt = 1;
        caps->PresentationCaps.NoSameBitmapTransparentBlt = 1;
        caps->PresentationCaps.AlignmentShift = 2;
#ifdef G7_LAB_TRIANGLE
        caps->GammaRampCaps.Gamma_Rgb256x3x16 = 1;
        caps->FlipCaps.FlipImmediateMmIo = 1;
        if (a->irq) {
            caps->FlipCaps.FlipOnVSyncMmIo = 1;
            caps->FlipCaps.FlipOnVSyncWithNoWait = 1;
            caps->FlipCaps.FlipInterval = 1;
            caps->MaxQueuedFlipOnVSync = 1;
        }
#endif
        caps->WDDMVersion = DXGKDDI_WDDMv1;
        return STATUS_SUCCESS;
    }
    if (q->Type == DXGKQAITYPE_QUERYSEGMENT) {
        DXGK_QUERYSEGMENTOUT *seg = q->pOutputData;
        if (q->OutputDataSize < sizeof(*seg))
            return STATUS_BUFFER_TOO_SMALL;
        if (seg->pSegmentDescriptor) {
            DXGK_SEGMENTDESCRIPTOR *v = seg->pSegmentDescriptor;
            if (seg->NbSegment < 2)
                return STATUS_INVALID_PARAMETER;
            RtlZeroMemory(v, sizeof(*v));
            v->CpuTranslatedAddress = a->base;
            v->Size = a->bytes;
            v->Flags.CpuVisible = 1;
            v++;
            RtlZeroMemory(v, sizeof(*v));
            v->BaseAddress.QuadPart = APERTURE_BASE;
            v->Size = APERTURE_BYTES;
            v->CommitLimit = APERTURE_BYTES;
            v->Flags.Aperture = 1;
            v->Flags.CacheCoherent = 1;
        }
        seg->NbSegment = 2;
        seg->PagingBufferSegmentId = 0;
        seg->PagingBufferSize = 65536;
        seg->PagingBufferPrivateDataSize = 0;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7CreateDevice(IN_CONST_HANDLE a, INOUT_PDXGKARG_CREATEDEVICE d) {
    trace("CreateDevice", d->Flags.Value & 3);
    d->hDevice = a;
    return STATUS_SUCCESS;
}
static NTSTATUS G7DestroyDevice(IN_CONST_HANDLE device) {
    trace("DestroyDevice", 0);
    return STATUS_SUCCESS;
}
static NTSTATUS G7CreateContext(IN_CONST_HANDLE device, INOUT_PDXGKARG_CREATECONTEXT c) {
    trace("CreateContext", c->Flags.Value);
    if (c->NodeOrdinal)
        return STATUS_INVALID_PARAMETER;
    c->ContextInfo.DmaBufferSize = 65536;
    c->ContextInfo.DmaBufferSegmentSet = 0;
    c->ContextInfo.DmaBufferPrivateDataSize = 12288;
    c->ContextInfo.AllocationListSize = 256;
    c->ContextInfo.PatchLocationListSize = 256;
    c->hContext = device;
    return STATUS_SUCCESS;
}
static NTSTATUS G7DestroyContext(IN_CONST_HANDLE ctx) {
    trace("DestroyContext", 0);
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryCurrentFence(IN_CONST_HANDLE a, INOUT_PDXGKARG_QUERYCURRENTFENCE q) {
    trace("Fence", q->NodeOrdinal);
    q->CurrentFence = ((ADAPTER *)a)->completed;
    return STATUS_SUCCESS;
}
#include "modes.inc"
#include "memory.inc"
#include "present.inc"
#include "dispatch.inc"
NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING key) {
    DRIVER_INITIALIZATION_DATA init = {0};
    init.Version = DXGKDDI_INTERFACE_VERSION_WIN7;
    init.DxgkDdiAddDevice = G7AddDevice;
    init.DxgkDdiStartDevice = G7StartDevice;
    init.DxgkDdiStopDevice = G7StopDevice;
    init.DxgkDdiRemoveDevice = G7RemoveDevice;
    init.DxgkDdiDispatchIoRequest = G7DispatchIoRequest;
    init.DxgkDdiInterruptRoutine = G7InterruptRoutine;
    init.DxgkDdiDpcRoutine = G7DpcRoutine;
    init.DxgkDdiQueryChildRelations = G7QueryChildRelations;
    init.DxgkDdiQueryChildStatus = G7QueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = G7QueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = G7SetPowerState;
    init.DxgkDdiNotifyAcpiEvent = G7NotifyAcpiEvent;
    init.DxgkDdiResetDevice = G7ResetDevice;
    init.DxgkDdiUnload = G7Unload;
    init.DxgkDdiQueryInterface = G7QueryInterface;
    init.DxgkDdiQueryAdapterInfo = G7QueryAdapterInfo;
    init.DxgkDdiCreateDevice = G7CreateDevice;
    init.DxgkDdiCreateAllocation = G7CreateAllocation;
    init.DxgkDdiDestroyAllocation = G7DestroyAllocation;
    init.DxgkDdiDescribeAllocation = G7DescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = G7GetStandardAllocationDriverData;
    init.DxgkDdiAcquireSwizzlingRange = G7AcquireSwizzlingRange;
    init.DxgkDdiReleaseSwizzlingRange = G7ReleaseSwizzlingRange;
    init.DxgkDdiPatch = G7Patch;
    init.DxgkDdiSubmitCommand = G7SubmitCommand;
    init.DxgkDdiPreemptCommand = G7PreemptCommand;
    init.DxgkDdiBuildPagingBuffer = G7BuildPagingBuffer;
    init.DxgkDdiSetPalette = G7SetPalette;
    init.DxgkDdiSetPointerPosition = G7SetPointerPosition;
    init.DxgkDdiSetPointerShape = G7SetPointerShape;
    init.DxgkDdiResetFromTimeout = G7ResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = G7RestartFromTimeout;
    init.DxgkDdiEscape = G7Escape;
    init.DxgkDdiCollectDbgInfo = G7CollectDbgInfo;
    init.DxgkDdiQueryCurrentFence = G7QueryCurrentFence;
    init.DxgkDdiIsSupportedVidPn = G7IsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = G7RecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = G7EnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceAddress = G7SetVidPnSourceAddress;
    init.DxgkDdiSetVidPnSourceVisibility = G7SetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = G7CommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath = G7UpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = G7RecommendMonitorModes;
    init.DxgkDdiRecommendVidPnTopology = G7RecommendVidPnTopology;
    init.DxgkDdiGetScanLine = G7GetScanLine;
    init.DxgkDdiStopCapture = G7StopCapture;
    init.DxgkDdiControlInterrupt = G7ControlInterrupt;
    init.DxgkDdiDestroyDevice = G7DestroyDevice;
    init.DxgkDdiOpenAllocation = G7OpenAllocation;
    init.DxgkDdiCloseAllocation = G7CloseAllocation;
    init.DxgkDdiRender = G7Render;
    init.DxgkDdiPresent = G7Present;
    init.DxgkDdiCreateContext = G7CreateContext;
    init.DxgkDdiDestroyContext = G7DestroyContext;
    init.DxgkDdiRenderKm = G7RenderKm;
    init.DxgkDdiQueryVidPnHWCapability = G7QueryVidPnHWCapability;

    trace("Entry", init.Version);
    NTSTATUS status = DxgkInitialize(object, key, &init);
    trace("DxgkInitialize", status);
    return status;
}
