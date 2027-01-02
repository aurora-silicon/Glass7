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
    ADAPTER *a = hAdapter;
    if (!a || !pSetPointerPosition)
        return STATUS_INVALID_PARAMETER;
    if (!a->hw_cursor || !a->regs) {
        trace("!SetPointerPosition", 0);
        return STATUS_NOT_SUPPORTED;
    }
    if (pSetPointerPosition->VidPnSourceId != 0u)
        return STATUS_INVALID_PARAMETER;
    if (pSetPointerPosition->Flags.Reserved != 0u)
        return STATUS_NOT_SUPPORTED;

    KIRQL old_irql;
    KeAcquireSpinLock(&a->cur_lock, &old_irql);
    if (a->hw_cursor && a->regs) {
        BOOLEAN vis = pSetPointerPosition->Flags.Visible ? TRUE : FALSE;
        /* Per WDDM DXGKARG_SETPOINTERPOSITION contract, X and Y are already
         * top-left coordinates of the cursor image (win32k subtracted XHot/YHot)
         * and must be ignored when Flags.Visible is FALSE. */
        if (vis) {
            a->cur_x = pSetPointerPosition->X;
            a->cur_y = pSetPointerPosition->Y;
        }
        a->cur_visible = vis;
        BOOLEAN hw_vis = (a->cur_visible && a->cur_shape_valid && a->mode && a->visible)
                             ? TRUE
                             : FALSE;
        UINT32 ctrl = (hw_vis ? G7_CUR_CTRL_VISIBLE : 0u) |
                      ((a->cur_alpha_mode & 1u) ? G7_CUR_CTRL_PREMULT : 0u) |
                      ((a->cur_active_slot & 1u) << G7_CUR_CTRL_SLOT_SHIFT) |
                      ((a->cur_shape_w & 0xFFu) << G7_CUR_CTRL_W_SHIFT) |
                      ((a->cur_shape_h & 0xFFu) << G7_CUR_CTRL_H_SHIFT);
        G7_DISP_WRITE(a, G7_CUR_REG_POS, g7_cursor_pack_pos(a->cur_x, a->cur_y));
        G7_DISP_WRITE(a, G7_CUR_REG_CTRL, ctrl);
        KeMemoryBarrier();
        UINT32 seq = ++a->cur_kick_seq;
        if (seq == 0u)
            seq = ++a->cur_kick_seq;
        G7_DISP_WRITE(a, G7_CUR_REG_KICK, seq);
    }
    KeReleaseSpinLock(&a->cur_lock, old_irql);
    return STATUS_SUCCESS;
}
static NTSTATUS G7SetPointerShape(IN_CONST_HANDLE hAdapter,
                                  IN_CONST_PDXGKARG_SETPOINTERSHAPE pSetPointerShape) {
    ADAPTER *a = hAdapter;
    if (!a || !pSetPointerShape)
        return STATUS_INVALID_PARAMETER;
    if (!a->hw_cursor || !a->regs || !a->cur_slab) {
        trace("!SetPointerShape", 0);
        return STATUS_NOT_SUPPORTED;
    }
    if (pSetPointerShape->VidPnSourceId != 0u || !pSetPointerShape->pPixels)
        return STATUS_INVALID_PARAMETER;

    UINT32 fmt_flags = 0u;
    if (pSetPointerShape->Flags.Value == 1u)
        fmt_flags = G7_CUR_FMT_MONO;
    else if (pSetPointerShape->Flags.Value == 2u)
        fmt_flags = G7_CUR_FMT_COLOR;
    else if (pSetPointerShape->Flags.Value == 4u)
        fmt_flags = G7_CUR_FMT_MASKED_COLOR;
    else
        return STATUS_NOT_SUPPORTED;

    if (pSetPointerShape->Width == 0u || pSetPointerShape->Height == 0u ||
        pSetPointerShape->Width > G7_CUR_MAX_DIM || pSetPointerShape->Height > G7_CUR_MAX_DIM ||
        pSetPointerShape->XHot >= pSetPointerShape->Width ||
        pSetPointerShape->YHot >= pSetPointerShape->Height)
        return STATUS_INVALID_PARAMETER;

    ExAcquireFastMutex(&a->cur_shape_mutex);
    if (!a->hw_cursor || !a->cur_slab) {
        ExReleaseFastMutex(&a->cur_shape_mutex);
        return STATUS_DEVICE_NOT_READY;
    }
    UINT32 next_slot = a->cur_active_slot ^ 1u;
    PUCHAR slot_ptr = a->cur_slab + (SIZE_T)next_slot * G7_CUR_SLOT_BYTES;
    int ok = 0;
    __try {
        ok = g7_cursor_convert_shape(fmt_flags,
                                     pSetPointerShape->pPixels,
                                     pSetPointerShape->Width,
                                     pSetPointerShape->Height,
                                     pSetPointerShape->Pitch,
                                     pSetPointerShape->XHot,
                                     pSetPointerShape->YHot,
                                     slot_ptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExReleaseFastMutex(&a->cur_shape_mutex);
        return STATUS_INVALID_USER_BUFFER;
    }
    if (!ok) {
        ExReleaseFastMutex(&a->cur_shape_mutex);
        return STATUS_INVALID_PARAMETER;
    }
    KeMemoryBarrier();

    KIRQL old_irql;
    KeAcquireSpinLock(&a->cur_lock, &old_irql);
    if (a->hw_cursor && a->regs) {
        a->cur_active_slot = next_slot;
        a->cur_shape_w = pSetPointerShape->Width;
        a->cur_shape_h = pSetPointerShape->Height;
        a->cur_x_hot = pSetPointerShape->XHot;
        a->cur_y_hot = pSetPointerShape->YHot;
        a->cur_alpha_mode = 0u; /* Straight alpha for WDDM Color/Mono/MaskedColor */
        a->cur_shape_valid = TRUE;
        BOOLEAN hw_vis = (a->cur_visible && a->mode && a->visible) ? TRUE : FALSE;
        UINT32 ctrl = (hw_vis ? G7_CUR_CTRL_VISIBLE : 0u) |
                      ((a->cur_active_slot & 1u) << G7_CUR_CTRL_SLOT_SHIFT) |
                      G7_CUR_CTRL_SHAPE_DIRTY |
                      ((a->cur_shape_w & 0xFFu) << G7_CUR_CTRL_W_SHIFT) |
                      ((a->cur_shape_h & 0xFFu) << G7_CUR_CTRL_H_SHIFT);
        G7_DISP_WRITE(a, G7_CUR_REG_POS, g7_cursor_pack_pos(a->cur_x, a->cur_y));
        G7_DISP_WRITE(a, G7_CUR_REG_CTRL, ctrl);
        KeMemoryBarrier();
        UINT32 seq = ++a->cur_kick_seq;
        if (seq == 0u)
            seq = ++a->cur_kick_seq;
        G7_DISP_WRITE(a, G7_CUR_REG_KICK, seq);
    }
    KeReleaseSpinLock(&a->cur_lock, old_irql);
    ExReleaseFastMutex(&a->cur_shape_mutex);
    return STATUS_SUCCESS;
}
static NTSTATUS G7ResetFromTimeout(IN_CONST_HANDLE hAdapter) {
    trace("!ResetFromTimeout", 0);
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = hAdapter;
    if (a && a->render3d)
        g7_3d_reset_from_timeout(a);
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
static NTSTATUS G7GetScanLine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_GETSCANLINE pGetScanLine) {
#ifdef G7_LAB_TRIANGLE
    if (!hAdapter || !pGetScanLine || pGetScanLine->VidPnTargetId != 0)
        return STATUS_INVALID_PARAMETER;
    ADAPTER *a = hAdapter;
    UINT64 hz = (a->cur_hz >= 60u && a->cur_hz <= 240u) ? (UINT64)a->cur_hz : 60ull;
    if (a->disp_present && (a->disp_caps & G7_DISP_CAP_VSYNC_PHASE) != 0u && a->regs) {
        ULONG phase_us = G7_DISP_READ(a, G7_DISP_REG_VSYNC_PHASE_US);
        if (phase_us != 0xFFFFFFFFu) {
            UINT64 period_us = 1000000ull / hz;
            if (!period_us)
                period_us = 1ull;
            UINT64 in_frame_us = (UINT64)phase_us % period_us;
            UINT line = (UINT)((in_frame_us * (UINT64)TOTAL_HEIGHT) / period_us);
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
        }
    }
    LARGE_INTEGER freq = {0};
    LARGE_INTEGER now = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0) {
        pGetScanLine->InVerticalBlank = FALSE;
        pGetScanLine->ScanLine = 0;
        return STATUS_SUCCESS;
    }
    UINT64 ticks_per_sec = (UINT64)freq.QuadPart;
    UINT64 frame_ticks = ticks_per_sec / hz;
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
