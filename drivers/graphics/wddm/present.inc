/* One ordered software queue and optional virtual PCI interrupt. */
static BOOLEAN G7InterruptRoutine(IN_CONST_PVOID ctx, IN_ULONG message) {
    ADAPTER *a = ctx;
    if (!a->irq || !a->regs)
        return FALSE;
    volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
    ULONG mask = READ_REGISTER_ULONG(io + 1) & READ_REGISTER_ULONG(io + 2) & 3;
    if (!mask)
        return FALSE;
    UINT fence = READ_REGISTER_ULONG(io + 3);
    WRITE_REGISTER_ULONG(io + 1, mask);
    if (mask & 1) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};
        n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        n.DmaCompleted.SubmissionFenceId = fence;
        a->completed = fence;
        a->k.DxgkCbNotifyInterrupt(a->k.DeviceHandle, &n);
    }
    if (mask & 2) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = 0;
#ifdef G7_LAB_TRIANGLE
        n.CrtcVsync.PhysicalAddress.QuadPart = a->vsync_addr;
#else
        n.CrtcVsync.PhysicalAddress.QuadPart = a->offset;
#endif
        n.CrtcVsync.PhysicalAdapterMask = 1;
        a->k.DxgkCbNotifyInterrupt(a->k.DeviceHandle, &n);
    }
    a->k.DxgkCbQueueDpc(a->k.DeviceHandle);
    return TRUE;
}
static void G7DpcRoutine(IN_CONST_PVOID ctx) {
    ADAPTER *a = ctx;
    a->k.DxgkCbNotifyDpc(a->k.DeviceHandle);
}
static NTSTATUS G7ControlInterrupt(IN_CONST_HANDLE ctx, IN_CONST_DXGK_INTERRUPT_TYPE type,
                                   IN_BOOLEAN on) {
    ADAPTER *a = ctx;
    trace("ControlInterrupt", type);
    if (type != DXGK_INTERRUPT_CRTC_VSYNC)
        return STATUS_NOT_SUPPORTED;
    /* Without the Glass interrupt extension there is no VSync callback.
     * Win7's scheduler tolerates an unimplemented callback. Other errors
     * abort device creation and DXGI reports a misleading E_OUTOFMEMORY. */
    if (!a->irq || !a->regs)
        return STATUS_NOT_IMPLEMENTED;
    volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
    WRITE_REGISTER_ULONG(io + 2, on ? 3 : 1);
    return STATUS_SUCCESS;
}

#include "raster.inc"

/* Command records are kernel private. No user pointers survive submission. */
typedef struct {
    UINT dst, src, dst_pitch, src_pitch, width, height, color;
    BOOLEAN fill;
    BOOLEAN force_opaque;
} BLIT;
C_ASSERT(sizeof(BLIT) == 32);
typedef struct {
    UINT count, src_base, dst_base, src_index, dst_index;
#ifdef G7_LAB_TRIANGLE
    UINT flip_segment;
    BOOLEAN flip;
#endif
    // Empty for ordinary Present and fast copy/fill. Only retain scalar raster
    // parameters, never the original command buffer or its subrectangle array.
    DXGK_RENDERKM_COMMAND raster;
    BLIT rects[256];
} BATCH;
C_ASSERT(sizeof(BATCH) <= 12288);
static BOOLEAN inside(RECT r, UINT width, UINT height) {
    return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
           (UINT)r.right <= width && (UINT)r.bottom <= height;
}
// The runtime may skip Patch for already resident allocations. Always initialize
// the current GPU offsets, then ask VidMm for relocation if residency changes.
static void references(BATCH *batch, const DXGK_ALLOCATIONLIST *list, UINT src, UINT dst,
                       ULONG *words, D3DDDI_PATCHLOCATIONLIST **patch) {
    batch->src_index = src;
    batch->dst_index = dst;
    batch->src_base = 0;
    if (src != MAXULONG) {
        batch->src_base = list[src].SegmentId ? list[src].PhysicalAddress.LowPart : MAXULONG;
        *(*patch)++ =
            (D3DDDI_PATCHLOCATIONLIST){.AllocationIndex = src, .SlotId = 0, .PatchOffset = 0};
    }
    batch->dst_base = list[dst].SegmentId ? list[dst].PhysicalAddress.LowPart : MAXULONG;
    *(*patch)++ = (D3DDDI_PATCHLOCATIONLIST){.AllocationIndex = dst, .SlotId = 1, .PatchOffset = 4};
    words[0] = batch->src_base;
    words[1] = batch->dst_base;
}
static NTSTATUS G7RenderKm(IN_CONST_HANDLE ctx, INOUT_PDXGKARG_RENDER q) {
    trace("RenderKm", q->CommandLength);
    if (!q->pDmaBufferPrivateData || q->DmaBufferPrivateDataSize < sizeof(BATCH) ||
        q->DmaSize < 8 || !q->pDmaBuffer || !q->pAllocationList || !q->pCommand ||
        !q->pPatchLocationListOut || q->PatchLocationListOutSize < 2 ||
        q->MultipassOffset >= q->CommandLength)
        return STATUS_INVALID_PARAMETER;
    UINT left = q->CommandLength - q->MultipassOffset;
    if (left < 8)
        return STATUS_INVALID_USER_BUFFER;
    const DXGK_RENDERKM_COMMAND *cmd =
        (const DXGK_RENDERKM_COMMAND *)((const UCHAR *)q->pCommand + q->MultipassOffset);
    if (cmd->CommandSize > left || cmd->CommandSize < 8)
        return STATUS_INVALID_USER_BUFFER;
    trace("Opcode", cmd->OpCode);
    trace("commandBytes", cmd->CommandSize);
    UINT src = MAXULONG, dst = MAXULONG, count = 0, color = 0;
    RECT dr = {0}, sr = {0};
    const RECT *clips = NULL;
    BATCH *batch = q->pDmaBufferPrivateData;
#ifdef G7_LAB_TRIANGLE
    batch->flip = FALSE;
    batch->flip_segment = 0;
#endif
    DXGK_RENDERKM_COMMAND *raster = &batch->raster;
    RtlZeroMemory(raster, sizeof(*raster));
    raster->OpCode = cmd->OpCode;
    switch (cmd->OpCode) {
    case DXGK_GDIOP_BITBLT: {
        const DXGK_GDIARG_BITBLT *b = &cmd->Command.BitBlt;
        if (cmd->CommandSize < FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command) + sizeof(*b))
            return STATUS_INVALID_USER_BUFFER;
        src = b->SrcAllocationIndex;
        dst = b->DstAllocationIndex;
        sr = b->SrcRect;
        dr = b->DstRect;
        count = b->NumSubRects;
        clips = b->pSubRects;
        raster->Command.BitBlt.Rop = b->Rop;
        raster->Command.BitBlt.Rop3 = b->Rop3;
        if (b->Rop == DXGK_GDIROP_SRCCOPY)
            raster->OpCode = 0;
        break;
    }
    case DXGK_GDIOP_COLORFILL: {
        const DXGK_GDIARG_COLORFILL *f = &cmd->Command.ColorFill;
        if (cmd->CommandSize < FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command) + sizeof(*f))
            return STATUS_INVALID_USER_BUFFER;
        dst = f->DstAllocationIndex;
        dr = f->DstRect;
        count = f->NumSubRects;
        clips = f->pSubRects;
        raster->Command.ColorFill.Color = color = f->Color;
        raster->Command.ColorFill.Rop = f->Rop;
        raster->Command.ColorFill.Rop3 = f->Rop3;
        if (f->Rop == DXGK_GDIROPCF_PATCOPY)
            raster->OpCode = 0;
        break;
    }
    case DXGK_GDIOP_ALPHABLEND: {
        const DXGK_GDIARG_ALPHABLEND *b = &cmd->Command.AlphaBlend;
        if (cmd->CommandSize < FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command) + sizeof(*b))
            return STATUS_INVALID_USER_BUFFER;
        src = b->SrcAllocationIndex;
        dst = b->DstAllocationIndex;
        sr = b->SrcRect;
        dr = b->DstRect;
        count = b->NumSubRects;
        clips = b->pSubRects;
        raster->Command.AlphaBlend.SourceHasAlpha = b->SourceHasAlpha;
        raster->Command.AlphaBlend.SourceConstantAlpha = b->SourceConstantAlpha;
        break;
    }
    case DXGK_GDIOP_TRANSPARENTBLT: {
        const DXGK_GDIARG_TRANSPARENTBLT *b = &cmd->Command.TransparentBlt;
        if (cmd->CommandSize < FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command) + sizeof(*b))
            return STATUS_INVALID_USER_BUFFER;
        src = b->SrcAllocationIndex;
        dst = b->DstAllocationIndex;
        sr = b->SrcRect;
        dr = b->DstRect;
        count = b->NumSubRects;
        clips = b->pSubRects;
        raster->Command.TransparentBlt.Flags = b->Flags;
        raster->Command.TransparentBlt.Color = b->Color;
        break;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
    if (!g7_raster_supported(cmd))
        return STATUS_NOT_SUPPORTED;
    if (dst >= q->AllocationListSize ||
        (cmd->OpCode != DXGK_GDIOP_COLORFILL && src >= q->AllocationListSize))
        return STATUS_INVALID_HANDLE;
    const SURFACE *d = q->pAllocationList[dst].hDeviceSpecificAllocation;
    const SURFACE *s = src == MAXULONG ? NULL : q->pAllocationList[src].hDeviceSpecificAllocation;
    if (!d || (src != MAXULONG && !s))
        return STATUS_INVALID_HANDLE;
    // The copy loop handles only a one-to-one pixel mapping. Decline scaling
    // rather than sampling the wrong pixels or spanning the source rectangle.
    if (s && ((INT64)sr.right - sr.left != (INT64)dr.right - dr.left ||
              (INT64)sr.bottom - sr.top != (INT64)dr.bottom - dr.top))
        return STATUS_NOT_SUPPORTED;
    if (count > RTL_NUMBER_OF(batch->rects))
        return STATUS_INVALID_PARAMETER;
    if (count) {
        ULONG_PTR offset = (ULONG_PTR)clips - (ULONG_PTR)cmd;
        if (offset > cmd->CommandSize || count * sizeof(RECT) > cmd->CommandSize - offset)
            return STATUS_INVALID_USER_BUFFER;
    } else {
        clips = &dr;
        count = 1;
    }
    batch->count = count;
    for (UINT i = 0; i < count; i++) {
        const RECT *r = clips + i;
        if (!inside(*r, d->width, d->height) || r->left < dr.left || r->top < dr.top ||
            r->right > dr.right || r->bottom > dr.bottom)
            return STATUS_INVALID_PARAMETER;
        BLIT *b = batch->rects + i;
        b->dst = r->top * d->pitch + r->left * 4;
        b->dst_pitch = d->pitch;
        b->width = r->right - r->left;
        b->height = r->bottom - r->top;
        b->fill = !s;
        b->force_opaque = FALSE;
        b->color = color;
        if (s) {
            INT64 x = (INT64)r->left - dr.left + sr.left, y = (INT64)r->top - dr.top + sr.top;
            if (x < 0 || y < 0 || x + b->width > s->width || y + b->height > s->height)
                return STATUS_INVALID_PARAMETER;
            b->src_pitch = s->pitch;
            b->src = (UINT)y * s->pitch + (UINT)x * 4;
        }
    }
    references(batch, q->pAllocationList, src, dst, q->pDmaBuffer, &q->pPatchLocationListOut);
    q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + 8;
    q->pDmaBufferPrivateData = batch + 1;
    if (cmd->CommandSize == left)
        return STATUS_SUCCESS;
    q->MultipassOffset += cmd->CommandSize;
    return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
}
#ifdef G7_LAB_TRIANGLE
C_ASSERT(G7_RENDER_MAX_RECTS <= RTL_FIELD_SIZE(BATCH, rects) / sizeof(BLIT));
static NTSTATUS G7Render(IN_CONST_HANDLE ctx, INOUT_PDXGKARG_RENDER q) {
    if (!q)
        return STATUS_INVALID_PARAMETER;
    trace("Render", q->CommandLength);
    if (!q->pDmaBufferPrivateData || q->DmaBufferPrivateDataSize < sizeof(BATCH) ||
        q->DmaSize < 8 || !q->pDmaBuffer || !q->pAllocationList || !q->pCommand ||
        !q->pPatchLocationListOut || q->PatchLocationListOutSize < 2 || q->MultipassOffset != 0)
        return STATUS_INVALID_PARAMETER;
    if (q->CommandLength < sizeof(G7_RENDER_BLT_HDR) ||
        q->CommandLength > G7_RENDER_CMD_BYTES(G7_RENDER_MAX_RECTS))
        return STATUS_INVALID_USER_BUFFER;
    BATCH *batch = q->pDmaBufferPrivateData;
    G7_RENDER_BLT_HDR hdr = {0};
    NTSTATUS status = STATUS_SUCCESS;
    __try {
        ProbeForRead((PVOID)q->pCommand, q->CommandLength, 4);
        RtlCopyMemory(&hdr, q->pCommand, sizeof(hdr));
        if (hdr.magic != G7_RENDER_MAGIC || hdr.opcode != G7_RENDER_OP_BLT ||
            hdr.rect_count < 1u || hdr.rect_count > G7_RENDER_MAX_RECTS ||
            q->CommandLength != G7_RENDER_CMD_BYTES(hdr.rect_count)) {
            status = STATUS_INVALID_USER_BUFFER;
            __leave;
        }
        if (hdr.src_alloc_idx >= q->AllocationListSize ||
            hdr.dst_alloc_idx >= q->AllocationListSize) {
            status = STATUS_INVALID_PARAMETER;
            __leave;
        }
        const SURFACE *s = q->pAllocationList[hdr.src_alloc_idx].hDeviceSpecificAllocation;
        const SURFACE *d = q->pAllocationList[hdr.dst_alloc_idx].hDeviceSpecificAllocation;
        if (!s || !d) {
            status = STATUS_INVALID_PARAMETER;
            __leave;
        }
        RtlZeroMemory(&batch->raster, sizeof(batch->raster));
        batch->flip = FALSE;
        batch->flip_segment = 0;
        batch->count = hdr.rect_count;
        BOOLEAN opaque = (hdr.force_opaque || s->format == D3DDDIFMT_X8R8G8B8 ||
                          d->format == D3DDDIFMT_X8R8G8B8)
                             ? TRUE
                             : FALSE;
        const UCHAR *rect_base = (const UCHAR *)q->pCommand + sizeof(G7_RENDER_BLT_HDR);
        for (UINT i = 0; i < hdr.rect_count; i++) {
            G7_RENDER_BLT_RECT r;
            RtlCopyMemory(&r, rect_base + (SIZE_T)i * sizeof(G7_RENDER_BLT_RECT), sizeof(r));
            if (r.width == 0 || r.height == 0 || r.src_x < 0 || r.src_y < 0 || r.dst_x < 0 ||
                r.dst_y < 0 || (UINT64)r.src_x + r.width > s->width ||
                (UINT64)r.src_y + r.height > s->height ||
                (UINT64)r.dst_x + r.width > d->width ||
                (UINT64)r.dst_y + r.height > d->height) {
                status = STATUS_INVALID_PARAMETER;
                __leave;
            }
            BLIT *b = batch->rects + i;
            b->dst = (UINT)r.dst_y * d->pitch + (UINT)r.dst_x * 4u;
            b->dst_pitch = d->pitch;
            b->src = (UINT)r.src_y * s->pitch + (UINT)r.src_x * 4u;
            b->src_pitch = s->pitch;
            b->width = r.width;
            b->height = r.height;
            b->fill = FALSE;
            b->force_opaque = opaque;
            b->color = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }
    if (!NT_SUCCESS(status))
        return status;
    references(batch, q->pAllocationList, hdr.src_alloc_idx, hdr.dst_alloc_idx, q->pDmaBuffer,
               &q->pPatchLocationListOut);
    q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + 8;
    q->pDmaBufferPrivateData = batch + 1;
    return STATUS_SUCCESS;
}
#endif
static NTSTATUS G7Present(IN_CONST_HANDLE ctx, INOUT_PDXGKARG_PRESENT p) {
    trace("Present", p->Flags.Value);
#ifdef G7_LAB_TRIANGLE
    if ((p->Flags.Value == 4u || p->Flags.Value == 12u) && !p->pDmaBuffer) {
        if (!p->pAllocationList)
            return STATUS_INVALID_PARAMETER;
        const SURFACE *src =
            p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation;
        if (!src)
            return STATUS_INVALID_PARAMETER;
        return STATUS_SUCCESS;
    }
#endif
    if (!p->pDmaBufferPrivateData || p->DmaBufferPrivateDataSize < sizeof(BATCH) ||
        p->DmaSize < 8 || !p->pDmaBuffer || !p->pAllocationList)
        return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
    if (p->Flags.Value != 1u && p->Flags.Value != 2u && p->Flags.Value != 4u &&
        p->Flags.Value != 12u)
        return STATUS_NOT_SUPPORTED;
    if (p->Flags.Flip) {
        const DXGK_ALLOCATIONLIST *sl = &p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX];
        const SURFACE *src = sl->hDeviceSpecificAllocation;
        if (!src)
            return STATUS_INVALID_PARAMETER;
        if (!p->pPatchLocationListOut || p->PatchLocationListOutSize < 1u)
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        BATCH *batch = p->pDmaBufferPrivateData;
        batch->raster.OpCode = 0;
        batch->count = 0;
        batch->flip = TRUE;
        batch->flip_segment = sl->SegmentId;
        batch->src_index = DXGK_PRESENT_SOURCE_INDEX;
        batch->dst_index = MAXULONG;
        batch->src_base = ((sl->SegmentId == 1 || sl->SegmentId == 2) &&
                           !sl->PhysicalAddress.HighPart)
                              ? sl->PhysicalAddress.LowPart
                              : MAXULONG;
        batch->dst_base = 0;
        *p->pPatchLocationListOut = (D3DDDI_PATCHLOCATIONLIST){
            .AllocationIndex = DXGK_PRESENT_SOURCE_INDEX, .SlotId = 0, .PatchOffset = 0};
        p->pPatchLocationListOut++;
        ((ULONG *)p->pDmaBuffer)[0] = batch->src_base;
        ((ULONG *)p->pDmaBuffer)[1] = 0;
        p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + 8;
        p->pDmaBufferPrivateData = batch + 1;
        return STATUS_SUCCESS;
    }
#else
    if (p->Flags.Value != 1 && p->Flags.Value != 2)
        return STATUS_NOT_SUPPORTED;
#endif
    const SURFACE *dst =
        p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation;
    const SURFACE *src =
        p->Flags.Blt ? p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation
                     : NULL;
    if (!dst || !inside(p->DstRect, dst->width, dst->height))
        return STATUS_INVALID_PARAMETER;
    if (p->Flags.Blt && (!src || !inside(p->SrcRect, src->width, src->height) ||
                         p->DstRect.right - p->DstRect.left != p->SrcRect.right - p->SrcRect.left ||
                         p->DstRect.bottom - p->DstRect.top != p->SrcRect.bottom - p->SrcRect.top))
        return STATUS_NOT_SUPPORTED;
    BATCH *batch = p->pDmaBufferPrivateData;
    UINT total = p->SubRectCnt ? p->SubRectCnt : 1;
    if (p->MultipassOffset >= total || (p->SubRectCnt && !p->pDstSubRects))
        return STATUS_INVALID_PARAMETER;
    batch->raster.OpCode = 0;
    batch->count = 0;
#ifdef G7_LAB_TRIANGLE
    batch->flip = FALSE;
    batch->flip_segment = 0;
#endif
    UINT i = p->MultipassOffset;
    for (; i < total && batch->count < RTL_NUMBER_OF(batch->rects); i++) {
        RECT r = p->SubRectCnt ? p->pDstSubRects[i] : p->DstRect;
        if (!inside(r, dst->width, dst->height) || r.left < p->DstRect.left ||
            r.top < p->DstRect.top || r.right > p->DstRect.right || r.bottom > p->DstRect.bottom)
            return STATUS_INVALID_PARAMETER;
        BLIT *b = &batch->rects[batch->count++];
        b->dst_pitch = dst->pitch;
        b->dst = r.top * dst->pitch + r.left * 4;
        b->height = r.bottom - r.top;
        b->width = r.right - r.left;
        b->fill = p->Flags.ColorFill;
        b->force_opaque = FALSE;
        b->color = p->Color;
        if (src) {
            b->src_pitch = src->pitch;
            b->src = (p->SrcRect.top + r.top - p->DstRect.top) * src->pitch +
                     (p->SrcRect.left + r.left - p->DstRect.left) * 4;
        }
    }
    // VidMm uses these references to make both surfaces resident before Patch.
    if (!p->pPatchLocationListOut || p->PatchLocationListOutSize < (src ? 2u : 1u))
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    references(batch, p->pAllocationList, src ? DXGK_PRESENT_SOURCE_INDEX : MAXULONG,
               DXGK_PRESENT_DESTINATION_INDEX, p->pDmaBuffer, &p->pPatchLocationListOut);
    p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + 8;
    p->pDmaBufferPrivateData = batch + 1;
    if (i == total)
        return STATUS_SUCCESS;
    p->MultipassOffset = i;
    return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
}
static NTSTATUS G7Patch(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_PATCH p) {
    trace("Patch", p->Flags.Value);
    if (p->Flags.Paging || p->Flags.NullRendering)
        return STATUS_SUCCESS;
    if (!p->pAllocationList || !p->pDmaBufferPrivateData ||
        p->DmaBufferPrivateDataSize < sizeof(BATCH) || !p->pDmaBuffer || p->DmaBufferSize < 8)
        return STATUS_INVALID_PARAMETER;
    BATCH *b = p->pDmaBufferPrivateData;
#ifdef G7_LAB_TRIANGLE
    if (b->flip) {
        if (b->dst_index != MAXULONG || b->src_index == MAXULONG ||
            b->src_index >= p->AllocationListSize)
            return STATUS_INVALID_HANDLE;
        const DXGK_ALLOCATIONLIST *s = p->pAllocationList + b->src_index;
        if (s->PhysicalAddress.HighPart || (s->SegmentId != 1 && s->SegmentId != 2))
            return STATUS_INVALID_PARAMETER;
        b->flip_segment = s->SegmentId;
        b->src_base = s->PhysicalAddress.LowPart;
        ((ULONG *)p->pDmaBuffer)[0] = b->src_base;
        ((ULONG *)p->pDmaBuffer)[1] = 0;
        return STATUS_SUCCESS;
    }
#endif
    if (b->dst_index >= p->AllocationListSize ||
        (b->src_index != MAXULONG && b->src_index >= p->AllocationListSize))
        return STATUS_INVALID_HANDLE;
    const DXGK_ALLOCATIONLIST *d = p->pAllocationList + b->dst_index;
    if (d->PhysicalAddress.HighPart || !d->SegmentId)
        return STATUS_INVALID_PARAMETER;
    b->dst_base = d->PhysicalAddress.LowPart;
    if (b->src_index != MAXULONG) {
        const DXGK_ALLOCATIONLIST *s = p->pAllocationList + b->src_index;
        if (s->PhysicalAddress.HighPart || !s->SegmentId)
            return STATUS_INVALID_PARAMETER;
        b->src_base = s->PhysicalAddress.LowPart;
    }
    ((ULONG *)p->pDmaBuffer)[0] = b->src_base;
    ((ULONG *)p->pDmaBuffer)[1] = b->dst_base;
    return STATUS_SUCCESS;
}
// Translate a row through the guest's own coherent MDL mappings. A row that
// crosses a page boundary must remain contiguous in the locked MDL.
static PUCHAR row_address(ADAPTER *a, UINT64 off, SIZE_T bytes) {
    if (off < a->bytes && bytes <= a->bytes - off)
        return a->fb + off;
    if (off < APERTURE_BASE || off >= APERTURE_BASE + APERTURE_BYTES ||
        bytes > APERTURE_BASE + APERTURE_BYTES - off)
        return NULL;
    off -= APERTURE_BASE;
    UINT page = (UINT)(off >> PAGE_SHIFT);
    PUCHAR first = a->aperture[page];
    if (!first)
        return NULL;
    UINT last = (UINT)((off + bytes - 1) >> PAGE_SHIFT);
    for (UINT j = page + 1; j <= last; j++)
        if (a->aperture[j] != first + ((SIZE_T)(j - page) << PAGE_SHIFT))
            return NULL;
    return first + (off & (PAGE_SIZE - 1));
}
static NTSTATUS blit(ADAPTER *a, const BATCH *batch) {
    if (!batch->count || batch->count > RTL_NUMBER_OF(batch->rects) || !a->fb)
        return STATUS_INVALID_PARAMETER;
    for (UINT i = 0; i < batch->count; i++) {
        const BLIT *b = batch->rects + i;
        if (!b->height || b->height > 4096 || !b->width || b->width > 4096)
            return STATUS_INVALID_PARAMETER;
        UINT64 dst = (UINT64)batch->dst_base + b->dst;
        UINT64 src = b->fill ? 0 : (UINT64)batch->src_base + b->src;
        SIZE_T row = b->width * 4;
        for (UINT line = 0; line < b->height; line++) {
            UINT y = dst > src && !b->fill ? b->height - 1 - line : line;
            PUCHAR d = row_address(a, dst + (UINT64)y * b->dst_pitch, row);
            if (!d)
                return STATUS_INVALID_PARAMETER;
            if (batch->raster.OpCode) {
                ULONG *out = (ULONG *)d;
                const ULONG *in =
                    b->fill ? NULL
                            : (const ULONG *)row_address(a, src + (UINT64)y * b->src_pitch, row);
                if (!b->fill && !in)
                    return STATUS_INVALID_PARAMETER;
                for (UINT pixel = 0; pixel < b->width; ++pixel) {
                    UINT x = in && dst > src ? b->width - 1 - pixel : pixel;
                    out[x] = g7_raster_pixel(&batch->raster, in ? in[x] : 0, out[x]);
                }
            } else if (b->fill) {
                for (UINT x = 0; x < b->width; x++)
                    ((ULONG *)d)[x] = b->color;
            } else {
                PUCHAR from = row_address(a, src + (UINT64)y * b->src_pitch, row);
                if (!from)
                    return STATUS_INVALID_PARAMETER;
                if (b->force_opaque) {
                    ULONG *out = (ULONG *)d;
                    const ULONG *in = (const ULONG *)from;
                    for (UINT pixel = 0; pixel < b->width; ++pixel) {
                        UINT x = dst > src ? b->width - 1 - pixel : pixel;
                        out[x] = in[x] | 0xFF000000u;
                    }
                } else {
                    RtlMoveMemory(d, from, row);
                }
            }
        }
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}
typedef struct {
    ADAPTER *a;
    UINT fence;
    BOOLEAN preempt;
} FINISH;
static BOOLEAN notify(PVOID ctx) {
    FINISH *f = ctx;
    ADAPTER *a = f->a;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};
    if (f->preempt) {
        n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
        n.DmaPreempted.PreemptionFenceId = f->fence;
        n.DmaPreempted.LastCompletedFenceId = a->completed;
    } else {
        n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        n.DmaCompleted.SubmissionFenceId = f->fence;
        a->completed = f->fence;
    }
    a->k.DxgkCbNotifyInterrupt(a->k.DeviceHandle, &n);
    a->k.DxgkCbQueueDpc(a->k.DeviceHandle);
    return TRUE;
}
static NTSTATUS finish(ADAPTER *a, UINT fence, BOOLEAN preempt) {
    if (!preempt && a->irq && a->regs) {
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)a->regs + 0x60c), fence);
        return STATUS_SUCCESS;
    }
    FINISH f = {a, fence, preempt};
    BOOLEAN done = FALSE;
    NTSTATUS s = a->k.DxgkCbSynchronizeExecution(a->k.DeviceHandle, notify, &f, 0, &done);
    return NT_SUCCESS(s) && !done ? STATUS_UNSUCCESSFUL : s;
}
static NTSTATUS G7SubmitCommand(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_SUBMITCOMMAND q) {
    ADAPTER *a = ctx;
    trace("Submit", q->Flags.Value);
    if (!q->Flags.NullRendering && !q->Flags.Paging) {
        if (!q->pDmaBufferPrivateData || q->DmaBufferPrivateDataSize < sizeof(BATCH))
            return STATUS_NOT_SUPPORTED;
#ifdef G7_LAB_TRIANGLE
        const BATCH *batch = q->pDmaBufferPrivateData;
        if (batch->flip) {
            UINT src_base = batch->src_base;
            if (batch->flip_segment == 1) {
                if ((src_base & 3u) || WIDTH * HEIGHT * 4u > a->bytes ||
                    src_base > a->bytes - WIDTH * HEIGHT * 4u)
                    return STATUS_INVALID_PARAMETER;
                a->offset = src_base;
                if (a->mode && a->regs)
                    scanout(a);
                a->vsync_addr = src_base;
            } else if (batch->flip_segment == 2) {
                NTSTATUS s = g7_scanout_aperture(a, src_base);
                if (!NT_SUCCESS(s))
                    return s;
                a->vsync_addr = src_base;
            } else {
                return STATUS_INVALID_PARAMETER;
            }
            return finish(a, q->SubmissionFenceId, FALSE);
        }
#endif
        NTSTATUS s = blit(a, q->pDmaBufferPrivateData);
        if (!NT_SUCCESS(s))
            return s;
    }
    return finish(a, q->SubmissionFenceId, FALSE);
}
static NTSTATUS G7PreemptCommand(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_PREEMPTCOMMAND q) {
    trace("Preempt", q->PreemptionFenceId);
    return finish(ctx, q->PreemptionFenceId, TRUE);
}
