/* Unsupported interfaces decline the operation. The adapter advertises
 * no hardware pointer, overlays or swizzling ranges. */
static NTSTATUS G7DispatchIoRequest(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG VidPnSourceId,
                                    IN_PVIDEO_REQUEST_PACKET VideoRequestPacket) {
    trace("!DispatchIoRequest", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7NotifyAcpiEvent(IN_CONST_PVOID MiniportDeviceContext,
                                  IN_DXGK_EVENT_TYPE EventType, IN_ULONG Event, IN_PVOID Argument,
                                  OUT_PULONG AcpiFlags) {
    trace("!NotifyAcpiEvent", 0);
    return STATUS_NOT_SUPPORTED;
}
static void G7ResetDevice(IN_CONST_PVOID MiniportDeviceContext) { trace("!ResetDevice", 0); }
static void G7Unload(void) { trace("!Unload", 0); }
static NTSTATUS G7QueryInterface(IN_CONST_PVOID MiniportDeviceContext,
                                 IN_PQUERY_INTERFACE QueryInterface) {
    trace("!QueryInterface", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS
G7AcquireSwizzlingRange(IN_CONST_HANDLE hAdapter,
                        INOUT_PDXGKARG_ACQUIRESWIZZLINGRANGE pAcquireSwizzlingRange) {
    trace("!AcquireSwizzlingRange", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS
G7ReleaseSwizzlingRange(IN_CONST_HANDLE hAdapter,
                        IN_CONST_PDXGKARG_RELEASESWIZZLINGRANGE pReleaseSwizzlingRange) {
    trace("!ReleaseSwizzlingRange", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7SetPalette(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETPALETTE pSetPalette) {
    trace("!SetPalette", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7SetPointerPosition(IN_CONST_HANDLE hAdapter,
                                     IN_CONST_PDXGKARG_SETPOINTERPOSITION pSetPointerPosition) {
    trace("!SetPointerPosition", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7SetPointerShape(IN_CONST_HANDLE hAdapter,
                                  IN_CONST_PDXGKARG_SETPOINTERSHAPE pSetPointerShape) {
    trace("!SetPointerShape", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7ResetFromTimeout(IN_CONST_HANDLE hAdapter) {
    trace("!ResetFromTimeout", 0);
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = hAdapter;
    if (a && a->accel2d)
        (void)g7_2d_sync_read(a, 0u);
    return STATUS_SUCCESS;
#else
    (void)hAdapter;
    return STATUS_NOT_SUPPORTED;
#endif
}
static NTSTATUS G7RestartFromTimeout(IN_CONST_HANDLE hAdapter) {
    trace("!RestartFromTimeout", 0);
#ifdef G7_LAB_TRIANGLE
    (void)hAdapter;
    return STATUS_SUCCESS;
#else
    (void)hAdapter;
    return STATUS_NOT_SUPPORTED;
#endif
}
#ifdef G7_LAB_TRIANGLE
#include "triangle_escape.inc"
#else
static NTSTATUS G7Escape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ESCAPE pEscape) {
    trace("!Escape", 0);
    return STATUS_NOT_SUPPORTED;
}
#endif
static NTSTATUS G7CollectDbgInfo(IN_CONST_HANDLE hAdapter,
                                 IN_CONST_PDXGKARG_COLLECTDBGINFO pCollectDbgInfo) {
    trace("!CollectDbgInfo", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7RecommendFunctionalVidPn(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_RECOMMENDFUNCTIONALVIDPN_CONST pRecommendFunctionalVidPn) {
    trace("!RecommendFunctionalVidPn", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS
G7RecommendVidPnTopology(IN_CONST_HANDLE hAdapter,
                         IN_CONST_PDXGKARG_RECOMMENDVIDPNTOPOLOGY_CONST pRecommendVidPnTopology) {
    trace("!RecommendVidPnTopology", 0);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7GetScanLine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_GETSCANLINE pGetScanLine) {
#ifdef G7_LAB_TRIANGLE
    if (!hAdapter || !pGetScanLine || pGetScanLine->VidPnTargetId != 0)
        return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER freq = {0};
    LARGE_INTEGER now = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0) {
        pGetScanLine->InVerticalBlank = FALSE;
        pGetScanLine->ScanLine = 0;
        return STATUS_SUCCESS;
    }
    UINT64 ticks_per_sec = (UINT64)freq.QuadPart;
    UINT64 frame_ticks = ticks_per_sec / 60ull;
    if (!frame_ticks)
        frame_ticks = 1ull;
    UINT64 in_frame = (UINT64)now.QuadPart % frame_ticks;
    while (frame_ticks > (~(UINT64)0 / (UINT64)TOTAL_HEIGHT)) {
        frame_ticks >>= 1;
        in_frame >>= 1;
    }
    UINT line = (UINT)((in_frame * (UINT64)TOTAL_HEIGHT) / frame_ticks);
    if (line >= TOTAL_HEIGHT)
        line = TOTAL_HEIGHT - 1u;
    if (line >= HEIGHT) {
        pGetScanLine->InVerticalBlank = TRUE;
        pGetScanLine->ScanLine = 0;
    } else {
        pGetScanLine->InVerticalBlank = FALSE;
        pGetScanLine->ScanLine = line;
    }
    return STATUS_SUCCESS;
#else
    trace("!GetScanLine", 0);
    return STATUS_NOT_SUPPORTED;
#endif
}
static NTSTATUS G7StopCapture(IN_CONST_HANDLE hAdapter,
                              IN_CONST_PDXGKARG_STOPCAPTURE pStopCapture) {
    trace("!StopCapture", 0);
    return STATUS_NOT_SUPPORTED;
}
#ifndef G7_LAB_TRIANGLE
static NTSTATUS G7Render(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_RENDER pRender) {
    trace("!Render", 0);
    return STATUS_NOT_SUPPORTED;
}
#endif
