/* One ordered software queue and optional virtual PCI interrupt. */
static BOOLEAN G7InterruptRoutine(IN_CONST_PVOID ctx, IN_ULONG message) {
    ADAPTER *a = ctx;
    if (!a->irq || !a->regs)
        return FALSE;
    volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
    ULONG mask = READ_REGISTER_ULONG(io + 1) & READ_REGISTER_ULONG(io + 2) & 3;
    if (!mask)
        return FALSE;
    /* Clear pending IRQ bits BEFORE reading the completed fence register so a
     * concurrent finish() write to io+3 cannot have its pending bit wiped after
     * we read an older fence (which otherwise strands a DMA fence and triggers
     * Win7 TDR 0x116). */
    WRITE_REGISTER_ULONG(io + 1, mask);
    UINT fence = READ_REGISTER_ULONG(io + 3);
    if ((mask & 1) || (fence != 0u && fence != a->completed)) {
        if (fence != a->completed) {
            DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};
            n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
            n.DmaCompleted.SubmissionFenceId = fence;
            a->completed = fence;
            a->k.DxgkCbNotifyInterrupt(a->k.DeviceHandle, &n);
        }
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
    BOOLEAN sync_vram_dst;
    UCHAR src_is_gdi, dst_is_gdi;
    UINT32 src_surf_id, dst_surf_id;
    UINT32 src_seg, dst_seg;
    UINT32 src_w, src_h, src_pitch, src_fmt;
    UINT32 dst_w, dst_h, dst_pitch, dst_fmt;
#endif
    // Empty for ordinary Present and fast copy/fill. Only retain scalar raster
    // parameters, never the original command buffer or its subrectangle array.
    DXGK_RENDERKM_COMMAND raster;
    BLIT rects[256];
} BATCH;
C_ASSERT(sizeof(BATCH) <= G7_DMA_PRIV_BYTES);

#ifdef G7_LAB_TRIANGLE
#define G7_PRIV_MAGIC_ACCEL2D 0x44323747u /* 'G72D', disjoint from BATCH.count (<= 256) */

typedef struct {
    UINT32 alloc_idx;
    UINT32 surf_id;
    UINT32 width;
    UINT32 height;
    UINT32 pitch;
    UINT32 format; /* G7_2D_FMT_X8R8G8B8 or G7_2D_FMT_A8R8G8B8 */
    UINT32 seg;    /* 1 or 2 (0 if not yet resident before G7Patch) */
    UINT32 base;   /* PhysicalAddress.LowPart */
    UINT32 is_dst; /* non-zero if written by any op in batch */
    UINT32 is_gdi; /* non-zero if D3DKMDT_STANDARDALLOCATION_GDISURFACE (live CPU GDI) */
} G7_ACCEL2D_PRIV_SURF;

typedef struct {
    UINT32               magic;      /* G7_PRIV_MAGIC_ACCEL2D */
    UINT32               surf_count; /* 1 .. G7_2D_MAX_SURFACES */
    UINT32               op_count;   /* 1 .. G7_RENDER_2D_MAX_OPS */
    UINT32               op_bytes;   /* <= G7_RENDER_2D_MAX_OP_BYTES, 16-byte aligned */
    G7_ACCEL2D_PRIV_SURF surfs[G7_2D_MAX_SURFACES];
    UCHAR                ops[G7_RENDER_2D_MAX_OP_BYTES];
} G7_ACCEL2D_PRIV;
C_ASSERT(sizeof(G7_ACCEL2D_PRIV) <= G7_DMA_PRIV_BYTES);

static UINT32 g7_2d_fmt_from_d3d(D3DDDIFORMAT fmt) {
    if (fmt == D3DDDIFMT_X8R8G8B8)
        return G7_2D_FMT_X8R8G8B8;
    if (fmt == D3DDDIFMT_A8R8G8B8)
        return G7_2D_FMT_A8R8G8B8;
    return 0u;
}

static BOOLEAN g7_2d_rect_nonempty(const G7_2D_RECT *r) {
    return (r->left < r->right && r->top < r->bottom) ? TRUE : FALSE;
}

static BOOLEAN g7_2d_rect_inside(const G7_2D_RECT *r, UINT32 w, UINT32 h) {
    return (r->left >= 0 && r->top >= 0 && r->right > r->left && r->bottom > r->top &&
            (UINT32)r->right <= w && (UINT32)r->bottom <= h)
               ? TRUE
               : FALSE;
}

static void g7_batch_set_meta(BATCH *batch, const DXGK_ALLOCATIONLIST *list, UINT src, UINT dst) {
    batch->src_surf_id = 0u;
    batch->dst_surf_id = 0u;
    batch->src_is_gdi = 0u;
    batch->dst_is_gdi = 0u;
    batch->src_seg = 0u;
    batch->dst_seg = 0u;
    batch->src_w = batch->src_h = batch->src_pitch = batch->src_fmt = 0u;
    batch->dst_w = batch->dst_h = batch->dst_pitch = batch->dst_fmt = 0u;
    if (src != MAXULONG) {
        const G7_ALLOC *sa = (const G7_ALLOC *)list[src].hDeviceSpecificAllocation;
        if (sa && sa->magic == G7_ALLOC_MAGIC) {
            batch->src_surf_id = sa->surf_id;
            batch->src_is_gdi = (sa->s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE) ? 1u : 0u;
            batch->src_w = sa->s.width;
            batch->src_h = sa->s.height;
            batch->src_pitch = sa->s.pitch;
            batch->src_fmt = g7_2d_fmt_from_d3d(sa->s.format);
        }
        batch->src_seg = list[src].SegmentId;
    }
    if (dst != MAXULONG) {
        const G7_ALLOC *da = (const G7_ALLOC *)list[dst].hDeviceSpecificAllocation;
        if (da && da->magic == G7_ALLOC_MAGIC) {
            batch->dst_surf_id = da->surf_id;
            batch->dst_is_gdi = (da->s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE) ? 1u : 0u;
            batch->dst_w = da->s.width;
            batch->dst_h = da->s.height;
            batch->dst_pitch = da->s.pitch;
            batch->dst_fmt = g7_2d_fmt_from_d3d(da->s.format);
        }
        batch->dst_seg = list[dst].SegmentId;
    }
}
#endif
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
    if (!q->pDmaBufferPrivateData || q->DmaSize < 8 || !q->pDmaBuffer || !q->pAllocationList ||
        !q->pCommand || !q->pPatchLocationListOut || q->PatchLocationListOutSize < 2 ||
        q->MultipassOffset >= q->CommandLength)
        return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
    if (q->DmaBufferPrivateDataSize < G7_DMA_PRIV_BYTES)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
#else
    if (q->DmaBufferPrivateDataSize < sizeof(BATCH))
        return STATUS_INVALID_PARAMETER;
#endif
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
    ADAPTER *a = ctx;
    batch->flip = FALSE;
    batch->flip_segment = 0;
    batch->sync_vram_dst =
        (a && (a->accel2d_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u) ? FALSE : TRUE;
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
#ifdef G7_LAB_TRIANGLE
    g7_batch_set_meta(batch, q->pAllocationList, src, dst);
    q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + 8;
    q->pDmaBufferPrivateData = (PUCHAR)q->pDmaBufferPrivateData + G7_DMA_PRIV_BYTES;
#else
    q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + 8;
    q->pDmaBufferPrivateData = batch + 1;
#endif
    if (cmd->CommandSize == left)
        return STATUS_SUCCESS;
    q->MultipassOffset += cmd->CommandSize;
    return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
}
#ifdef G7_LAB_TRIANGLE
C_ASSERT(G7_RENDER_MAX_RECTS <= RTL_FIELD_SIZE(BATCH, rects) / sizeof(BLIT));

static BOOLEAN g7_priv_add_surf(G7_ACCEL2D_PRIV *priv,
                                const DXGK_ALLOCATIONLIST *alloc_list,
                                UINT alloc_list_size,
                                UINT32 alloc_idx,
                                BOOLEAN is_dst,
                                UINT32 *out_surf_idx) {
    if (alloc_idx >= alloc_list_size)
        return FALSE;
    const DXGK_ALLOCATIONLIST *al = &alloc_list[alloc_idx];
    const G7_ALLOC *rec = (const G7_ALLOC *)al->hDeviceSpecificAllocation;
    if (!rec || rec->magic != G7_ALLOC_MAGIC || rec->surf_id == 0u || rec->surf_id == 0xFFFFFFFFu)
        return FALSE;
    UINT32 fmt = g7_2d_fmt_from_d3d(rec->s.format);
    if (fmt == 0u)
        return FALSE;
    for (UINT32 k = 0u; k < priv->surf_count; ++k) {
        if (priv->surfs[k].surf_id == rec->surf_id) {
            if (is_dst)
                priv->surfs[k].is_dst = 1u;
            *out_surf_idx = k;
            return TRUE;
        }
    }
    if (priv->surf_count >= G7_2D_MAX_SURFACES)
        return FALSE;
    UINT32 idx = priv->surf_count++;
    G7_ACCEL2D_PRIV_SURF *ps = &priv->surfs[idx];
    ps->alloc_idx = alloc_idx;
    ps->surf_id = rec->surf_id;
    ps->width = rec->s.width;
    ps->height = rec->s.height;
    ps->pitch = rec->s.pitch;
    ps->format = fmt;
    ps->seg = (al->SegmentId == 1u || al->SegmentId == 2u) ? al->SegmentId : 0u;
    ps->base = (ps->seg != 0u && !al->PhysicalAddress.HighPart) ? al->PhysicalAddress.LowPart
                                                                : MAXULONG;
    ps->is_dst = is_dst ? 1u : 0u;
    ps->is_gdi = (rec->s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE) ? 1u : 0u;
    *out_surf_idx = idx;
    return TRUE;
}

static NTSTATUS G7Render(IN_CONST_HANDLE ctx, INOUT_PDXGKARG_RENDER q) {
    ADAPTER *a = ctx;
    if (!a || !q)
        return STATUS_INVALID_PARAMETER;
    trace("Render", q->CommandLength);
    if (!q->pDmaBufferPrivateData || q->DmaSize < 8 || !q->pDmaBuffer || !q->pAllocationList ||
        !q->pCommand || !q->pPatchLocationListOut || q->PatchLocationListOutSize < 2 ||
        q->MultipassOffset != 0)
        return STATUS_INVALID_PARAMETER;
    if (q->DmaBufferPrivateDataSize < G7_DMA_PRIV_BYTES)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    if (q->CommandLength < sizeof(UINT32))
        return STATUS_INVALID_USER_BUFFER;

    UINT32 magic = 0u;
    __try {
        ProbeForRead((PVOID)q->pCommand, q->CommandLength, 4);
        RtlCopyMemory(&magic, q->pCommand, sizeof(magic));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }

    if (magic == G7_RENDER_3D_MAGIC)
        return g7_3d_render_validate(a, q);

    if (magic == G7_RENDER_2D_MAGIC) {
        if (!a->accel2d)
            return STATUS_DEVICE_NOT_READY;
        if (q->CommandLength < sizeof(G7_RENDER_2D_HDR) + sizeof(G7_RENDER_OP_HDR) ||
            q->CommandLength > sizeof(G7_RENDER_2D_HDR) + G7_RENDER_2D_MAX_OP_BYTES)
            return STATUS_INVALID_USER_BUFFER;

        G7_ACCEL2D_PRIV *priv = (G7_ACCEL2D_PRIV *)q->pDmaBufferPrivateData;
        G7_RENDER_2D_HDR hdr = {0};
        NTSTATUS status = STATUS_SUCCESS;
        __try {
            ProbeForRead((PVOID)q->pCommand, q->CommandLength, 4);
            RtlCopyMemory(&hdr, q->pCommand, sizeof(hdr));
            if (hdr.magic != G7_RENDER_2D_MAGIC || hdr.flags != 0u ||
                hdr.op_count < 1u || hdr.op_count > G7_RENDER_2D_MAX_OPS ||
                hdr.op_bytes < sizeof(G7_RENDER_OP_HDR) || (hdr.op_bytes & 15u) != 0u ||
                hdr.op_bytes > G7_RENDER_2D_MAX_OP_BYTES ||
                q->CommandLength != sizeof(G7_RENDER_2D_HDR) + hdr.op_bytes) {
                status = STATUS_INVALID_USER_BUFFER;
                __leave;
            }
            /* Single copy into kernel memory prevents any TOCTOU double-fetch. */
            RtlCopyMemory(priv->ops, (const UCHAR *)q->pCommand + sizeof(G7_RENDER_2D_HDR),
                          hdr.op_bytes);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return STATUS_INVALID_USER_BUFFER;
        }
        if (!NT_SUCCESS(status))
            return status;

        priv->magic = G7_PRIV_MAGIC_ACCEL2D;
        priv->surf_count = 0u;
        priv->op_count = hdr.op_count;
        priv->op_bytes = hdr.op_bytes;

        UINT32 off = 0u;
        for (UINT32 i = 0u; i < hdr.op_count; ++i) {
            if (hdr.op_bytes - off < sizeof(G7_RENDER_OP_HDR))
                return STATUS_INVALID_USER_BUFFER;
            G7_RENDER_OP_HDR *oh = (G7_RENDER_OP_HDR *)(priv->ops + off);
            if (oh->size_bytes < sizeof(G7_RENDER_OP_HDR) || (oh->size_bytes & 15u) != 0u ||
                oh->size_bytes > hdr.op_bytes - off)
                return STATUS_INVALID_USER_BUFFER;

            UINT32 dst_si = 0u;
            if (!g7_priv_add_surf(priv, q->pAllocationList, q->AllocationListSize,
                                  oh->dst_alloc_idx, TRUE, &dst_si))
                return STATUS_INVALID_PARAMETER;
            const G7_ACCEL2D_PRIV_SURF *dst_s = &priv->surfs[dst_si];

            if (oh->opcode == G7_RENDER_OP_STRETCH) {
                if (oh->size_bytes != sizeof(G7_RENDER_CMD_STRETCH) ||
                    (oh->flags & ~G7_2D_BLT_FLAGS_VALID) != 0u)
                    return STATUS_INVALID_USER_BUFFER;
                UINT32 src_si = 0u;
                if (!g7_priv_add_surf(priv, q->pAllocationList, q->AllocationListSize,
                                      oh->src_alloc_idx, FALSE, &src_si))
                    return STATUS_INVALID_PARAMETER;
                const G7_ACCEL2D_PRIV_SURF *src_s = &priv->surfs[src_si];
                const G7_RENDER_CMD_STRETCH *c = (const G7_RENDER_CMD_STRETCH *)oh;
                if (!g7_2d_rect_inside(&c->src_rect, src_s->width, src_s->height) ||
                    !g7_2d_rect_inside(&c->dst_rect, dst_s->width, dst_s->height) ||
                    !g7_2d_rect_nonempty(&c->clip_rect))
                    return STATUS_INVALID_PARAMETER;
                if (src_s->surf_id == dst_s->surf_id) {
                    UINT64 sw = (UINT64)(UINT32)(c->src_rect.right - c->src_rect.left);
                    UINT64 sh = (UINT64)(UINT32)(c->src_rect.bottom - c->src_rect.top);
                    if (sw * sh * 4u > G7_2D_SCRATCH_BYTES)
                        return STATUS_INVALID_PARAMETER;
                }
                oh->opcode = G7_2D_OP_BLT;
                oh->src_alloc_idx = src_s->surf_id;
                oh->dst_alloc_idx = dst_s->surf_id;
            } else if (oh->opcode == G7_RENDER_OP_QUAD2D) {
                if (oh->size_bytes != sizeof(G7_RENDER_CMD_QUAD2D) ||
                    (oh->flags & ~G7_2D_QUAD_FLAGS_VALID) != 0u)
                    return STATUS_INVALID_USER_BUFFER;
                const G7_RENDER_CMD_QUAD2D *c = (const G7_RENDER_CMD_QUAD2D *)oh;
                if (c->mode > G7_2D_QUAD_MODE_TEX_MUL ||
                    c->filter > G7_2D_FILTER_LINEAR ||
                    c->addr_u > G7_2D_ADDR_WRAP ||
                    c->addr_v > G7_2D_ADDR_WRAP ||
                    c->blend > G7_2D_BLEND_STRAIGHT ||
                    c->force_a < -1 || c->force_a > 255 ||
                    c->pad[0] != 0u || c->pad[1] != 0u || c->pad[2] != 0u ||
                    c->reserved != 0u || !g7_2d_rect_nonempty(&c->clip_rect))
                    return STATUS_INVALID_USER_BUFFER;
                for (UINT32 k = 0u; k < 4u; ++k) {
                    if (c->mul_rgba[k] > 256u ||
                        !g7_2d_f32_bits_finite(c->v0_bits[k]) ||
                        !g7_2d_f32_bits_finite(c->v1_bits[k]) ||
                        !g7_2d_f32_bits_finite(c->v2_bits[k]))
                        return STATUS_INVALID_USER_BUFFER;
                }
                if (c->mode == G7_2D_QUAD_MODE_SOLID) {
                    oh->src_alloc_idx = 0u;
                } else {
                    UINT32 src_si = 0u;
                    if (!g7_priv_add_surf(priv, q->pAllocationList, q->AllocationListSize,
                                          oh->src_alloc_idx, FALSE, &src_si))
                        return STATUS_INVALID_PARAMETER;
                    const G7_ACCEL2D_PRIV_SURF *src_s = &priv->surfs[src_si];
                    if (src_s->surf_id == dst_s->surf_id &&
                        (UINT64)src_s->height * (UINT64)src_s->pitch > G7_2D_SCRATCH_BYTES)
                        return STATUS_INVALID_PARAMETER;
                    oh->src_alloc_idx = src_s->surf_id;
                }
                oh->opcode = G7_2D_OP_QUAD2D;
                oh->dst_alloc_idx = dst_s->surf_id;
            } else if (oh->opcode == G7_RENDER_OP_BLUR8) {
                if (oh->size_bytes != sizeof(G7_RENDER_CMD_BLUR8) ||
                    (oh->flags & ~G7_2D_BLUR_FLAGS_VALID) != 0u)
                    return STATUS_INVALID_USER_BUFFER;
                UINT32 src_si = 0u;
                if (!g7_priv_add_surf(priv, q->pAllocationList, q->AllocationListSize,
                                      oh->src_alloc_idx, FALSE, &src_si))
                    return STATUS_INVALID_PARAMETER;
                const G7_ACCEL2D_PRIV_SURF *src_s = &priv->surfs[src_si];
                const G7_RENDER_CMD_BLUR8 *c = (const G7_RENDER_CMD_BLUR8 *)oh;
                if (c->blend > G7_2D_BLEND_STRAIGHT ||
                    c->force_a < -1 || c->force_a > 255 ||
                    c->pad[0] != 0u || c->pad[1] != 0u || c->pad[2] != 0u ||
                    c->reserved[0] != 0u || c->reserved[1] != 0u || c->reserved[2] != 0u ||
                    !g7_2d_rect_nonempty(&c->dst_rect) || !g7_2d_rect_nonempty(&c->clip_rect))
                    return STATUS_INVALID_USER_BUFFER;
                if (!g7_2d_f32_bits_finite(c->uv_base_bits[0]) ||
                    !g7_2d_f32_bits_finite(c->uv_base_bits[1]) ||
                    !g7_2d_f32_bits_finite(c->du_dx_bits) ||
                    !g7_2d_f32_bits_finite(c->dv_dy_bits) ||
                    !g7_2d_f32_bits_finite(c->du_dy_bits) ||
                    !g7_2d_f32_bits_finite(c->dv_dx_bits))
                    return STATUS_INVALID_USER_BUFFER;
                for (UINT32 t = 0u; t < 8u; ++t) {
                    if (!g7_2d_f32_bits_finite(c->tap_du_bits[t]) ||
                        !g7_2d_f32_bits_finite(c->tap_dv_bits[t]))
                        return STATUS_INVALID_USER_BUFFER;
                    for (UINT32 ch = 0u; ch < 4u; ++ch) {
                        if (!g7_2d_f32_bits_finite(c->tap_weight_bits[t][ch]))
                            return STATUS_INVALID_USER_BUFFER;
                    }
                }
                for (UINT32 ch = 0u; ch < 4u; ++ch) {
                    if (!g7_2d_f32_bits_finite(c->const_add_bits[ch]))
                        return STATUS_INVALID_USER_BUFFER;
                }
                if (src_s->surf_id == dst_s->surf_id &&
                    (UINT64)src_s->height * (UINT64)src_s->pitch > G7_2D_SCRATCH_BYTES)
                    return STATUS_INVALID_PARAMETER;
                oh->opcode = G7_2D_OP_BLUR8;
                oh->src_alloc_idx = src_s->surf_id;
                oh->dst_alloc_idx = dst_s->surf_id;
            } else {
                return STATUS_INVALID_USER_BUFFER;
            }

            off += oh->size_bytes;
        }
        if (off != hdr.op_bytes || priv->surf_count == 0u)
            return STATUS_INVALID_USER_BUFFER;

        UINT dma_words = priv->surf_count;
        UINT dma_bytes = (dma_words * 4u + 7u) & ~7u;
        if (dma_bytes < 8u)
            dma_bytes = 8u;
        if (q->PatchLocationListOutSize < priv->surf_count || q->DmaSize < dma_bytes)
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;

        ULONG *words = (ULONG *)q->pDmaBuffer;
        RtlZeroMemory(words, dma_bytes);
        for (UINT32 k = 0u; k < priv->surf_count; ++k) {
            words[k] = priv->surfs[k].base;
            *q->pPatchLocationListOut++ = (D3DDDI_PATCHLOCATIONLIST){
                .AllocationIndex = priv->surfs[k].alloc_idx,
                .SlotId = k,
                .PatchOffset = k * 4u,
            };
        }
        q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + dma_bytes;
        q->pDmaBufferPrivateData = (PUCHAR)q->pDmaBufferPrivateData + G7_DMA_PRIV_BYTES;
        return STATUS_SUCCESS;
    }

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
        batch->sync_vram_dst = FALSE;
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
    g7_batch_set_meta(batch, q->pAllocationList, hdr.src_alloc_idx, hdr.dst_alloc_idx);
    q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + 8;
    q->pDmaBufferPrivateData = (PUCHAR)q->pDmaBufferPrivateData + G7_DMA_PRIV_BYTES;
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
    if (!p->pDmaBufferPrivateData || p->DmaSize < 8 || !p->pDmaBuffer || !p->pAllocationList)
        return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
    if (p->DmaBufferPrivateDataSize < G7_DMA_PRIV_BYTES)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
#else
    if (p->DmaBufferPrivateDataSize < sizeof(BATCH))
        return STATUS_INVALID_PARAMETER;
#endif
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
        batch->sync_vram_dst = FALSE;
        batch->src_index = DXGK_PRESENT_SOURCE_INDEX;
        batch->dst_index = MAXULONG;
        batch->src_base = ((sl->SegmentId == 1 || sl->SegmentId == 2) &&
                           !sl->PhysicalAddress.HighPart)
                              ? sl->PhysicalAddress.LowPart
                              : MAXULONG;
        batch->dst_base = 0;
        g7_batch_set_meta(batch, p->pAllocationList, DXGK_PRESENT_SOURCE_INDEX, MAXULONG);
        *p->pPatchLocationListOut = (D3DDDI_PATCHLOCATIONLIST){
            .AllocationIndex = DXGK_PRESENT_SOURCE_INDEX, .SlotId = 0, .PatchOffset = 0};
        p->pPatchLocationListOut++;
        ((ULONG *)p->pDmaBuffer)[0] = batch->src_base;
        ((ULONG *)p->pDmaBuffer)[1] = 0;
        p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + 8;
        p->pDmaBufferPrivateData = (PUCHAR)p->pDmaBufferPrivateData + G7_DMA_PRIV_BYTES;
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
    {
        ADAPTER *a = ctx;
        batch->flip = FALSE;
        batch->flip_segment = 0;
        batch->sync_vram_dst =
            (a && (a->accel2d_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u) ? FALSE : TRUE;
    }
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
#ifdef G7_LAB_TRIANGLE
    g7_batch_set_meta(batch, p->pAllocationList, src ? DXGK_PRESENT_SOURCE_INDEX : MAXULONG,
                      DXGK_PRESENT_DESTINATION_INDEX);
    p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + 8;
    p->pDmaBufferPrivateData = (PUCHAR)p->pDmaBufferPrivateData + G7_DMA_PRIV_BYTES;
#else
    p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + 8;
    p->pDmaBufferPrivateData = batch + 1;
#endif
    if (i == total)
        return STATUS_SUCCESS;
    p->MultipassOffset = i;
    return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
}
static NTSTATUS G7Patch(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_PATCH p) {
    trace("Patch", p->Flags.Value);
    if (p->Flags.Paging || p->Flags.NullRendering)
        return STATUS_SUCCESS;
    if (!p->pAllocationList || !p->pDmaBufferPrivateData || !p->pDmaBuffer || p->DmaBufferSize < 8)
        return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
    UINT priv_off = p->DmaBufferPrivateDataSubmissionStartOffset;
    if (priv_off > p->DmaBufferPrivateDataSize ||
        p->DmaBufferPrivateDataSize - priv_off < sizeof(BATCH))
        return STATUS_INVALID_PARAMETER;
    UINT dma_off = p->DmaBufferSubmissionStartOffset;
    if (dma_off > p->DmaBufferSize || p->DmaBufferSize - dma_off < 8u)
        return STATUS_INVALID_PARAMETER;
    PUCHAR priv_ptr = (PUCHAR)p->pDmaBufferPrivateData + priv_off;
    PUCHAR dma_ptr = (PUCHAR)p->pDmaBuffer + dma_off;
    if (*(const UINT32 *)priv_ptr == G7_PRIV_MAGIC_RENDER3D)
        return g7_3d_patch(p, priv_ptr, dma_ptr);
    if (*(const UINT32 *)priv_ptr == G7_PRIV_MAGIC_ACCEL2D) {
        if (p->DmaBufferPrivateDataSize - priv_off < sizeof(G7_ACCEL2D_PRIV))
            return STATUS_INVALID_PARAMETER;
        G7_ACCEL2D_PRIV *priv = (G7_ACCEL2D_PRIV *)priv_ptr;
        if (priv->surf_count == 0u || priv->surf_count > G7_2D_MAX_SURFACES ||
            p->DmaBufferSize - dma_off < priv->surf_count * 4u)
            return STATUS_INVALID_PARAMETER;
        ULONG *words = (ULONG *)dma_ptr;
        for (UINT32 k = 0u; k < priv->surf_count; ++k) {
            UINT idx = priv->surfs[k].alloc_idx;
            if (idx >= p->AllocationListSize)
                return STATUS_INVALID_HANDLE;
            const DXGK_ALLOCATIONLIST *al = p->pAllocationList + idx;
            if (al->PhysicalAddress.HighPart || (al->SegmentId != 1u && al->SegmentId != 2u))
                return STATUS_INVALID_PARAMETER;
            priv->surfs[k].seg = al->SegmentId;
            priv->surfs[k].base = al->PhysicalAddress.LowPart;
            words[k] = al->PhysicalAddress.LowPart;
        }
        return STATUS_SUCCESS;
    }
    BATCH *b = (BATCH *)priv_ptr;
    if (b->flip) {
        if (b->dst_index != MAXULONG || b->src_index == MAXULONG ||
            b->src_index >= p->AllocationListSize)
            return STATUS_INVALID_HANDLE;
        const DXGK_ALLOCATIONLIST *s = p->pAllocationList + b->src_index;
        if (s->PhysicalAddress.HighPart || (s->SegmentId != 1 && s->SegmentId != 2))
            return STATUS_INVALID_PARAMETER;
        b->flip_segment = s->SegmentId;
        b->src_seg = s->SegmentId;
        b->src_base = s->PhysicalAddress.LowPart;
        ((ULONG *)dma_ptr)[0] = b->src_base;
        ((ULONG *)dma_ptr)[1] = 0;
        return STATUS_SUCCESS;
    }
    if (b->dst_index >= p->AllocationListSize ||
        (b->src_index != MAXULONG && b->src_index >= p->AllocationListSize))
        return STATUS_INVALID_HANDLE;
    const DXGK_ALLOCATIONLIST *d = p->pAllocationList + b->dst_index;
    if (d->PhysicalAddress.HighPart || !d->SegmentId)
        return STATUS_INVALID_PARAMETER;
    b->dst_seg = d->SegmentId;
    b->dst_base = d->PhysicalAddress.LowPart;
    if (b->src_index != MAXULONG) {
        const DXGK_ALLOCATIONLIST *s = p->pAllocationList + b->src_index;
        if (s->PhysicalAddress.HighPart || !s->SegmentId)
            return STATUS_INVALID_PARAMETER;
        b->src_seg = s->SegmentId;
        b->src_base = s->PhysicalAddress.LowPart;
    }
    ((ULONG *)dma_ptr)[0] = b->src_base;
    ((ULONG *)dma_ptr)[1] = b->dst_base;
    return STATUS_SUCCESS;
#else
    if (p->DmaBufferPrivateDataSize < sizeof(BATCH))
        return STATUS_INVALID_PARAMETER;
    BATCH *b = p->pDmaBufferPrivateData;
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
#endif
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
    if (a->has_pci_irq) {
        BOOLEAN done = FALSE;
        NTSTATUS s = a->k.DxgkCbSynchronizeExecution(a->k.DeviceHandle, notify, &f, 0, &done);
        if (NT_SUCCESS(s) && done)
            return STATUS_SUCCESS;
    }
    KIRQL old_irql;
    KeAcquireSpinLock(&a->finish_lock, &old_irql);
    notify(&f);
    KeReleaseSpinLock(&a->finish_lock, old_irql);
    return STATUS_SUCCESS;
}
#ifdef G7_LAB_TRIANGLE
typedef struct {
    UINT32  first_page;
    UINT32  byte_off;
    UINT32  pfn_count;
    UINT32  pfn_hash;
    UINT32  pool_bytes;
    UINT32  total_bytes;
    UINT64  gdi_hash_lo;
    UINT64  gdi_hash_hi;
    BOOLEAN gdi_hash_computed;
    BOOLEAN gdi_cpu_changed;
} G7_2D_SURF_PREP;

static BOOLEAN g7_2d_prepare_surf(const ADAPTER *a, const G7_ACCEL2D_PRIV_SURF *s,
                                  G7_2D_SURF_PREP *out) {
    if (!s || s->surf_id == 0u || s->width == 0u || s->height == 0u || s->pitch < s->width * 4u ||
        (s->pitch & 3u) != 0u)
        return FALSE;
    UINT64 bytes = (UINT64)s->height * (UINT64)s->pitch;
    if (bytes == 0u || bytes > G7_2D_MAX_SURF_BYTES)
        return FALSE;
    UINT64 aligned_pool = (bytes + G7_2D_PAGE_SIZE - 1u) & ~((UINT64)G7_2D_PAGE_SIZE - 1u);
    out->pool_bytes = (UINT32)aligned_pool;
    out->total_bytes = (UINT32)bytes;
    out->gdi_hash_lo = 0ull;
    out->gdi_hash_hi = 0ull;
    out->gdi_hash_computed = FALSE;
    out->gdi_cpu_changed = FALSE;
    if (s->seg == G7_2D_SEG_VRAM) {
        if ((s->base & 3u) != 0u || bytes > a->bytes || s->base > a->bytes - bytes)
            return FALSE;
        out->first_page = 0u;
        out->byte_off = 0u;
        out->pfn_count = 0u;
        out->pfn_hash = 0u;
        return TRUE;
    }
    if (s->seg == G7_2D_SEG_APERTURE) {
        if (!a->aperture_pfn || s->base < APERTURE_BASE ||
            s->base >= APERTURE_BASE + APERTURE_BYTES)
            return FALSE;
        UINT32 rel = s->base - APERTURE_BASE;
        if ((rel & 3u) != 0u || bytes > APERTURE_BYTES - rel)
            return FALSE;
        UINT32 first_page = rel >> PAGE_SHIFT;
        UINT32 byte_off = rel & (PAGE_SIZE - 1u);
        UINT64 span = (UINT64)byte_off + bytes;
        UINT32 pfn_count = (UINT32)((span + PAGE_SIZE - 1u) >> PAGE_SHIFT);
        if (pfn_count == 0u || pfn_count > G7_2D_MAX_SURF_PFNS ||
            first_page >= APERTURE_PAGES || pfn_count > APERTURE_PAGES - first_page)
            return FALSE;
        UINT32 h = 2166136261u;
        for (UINT32 i = 0u; i < pfn_count; ++i) {
            UINT32 pfn = a->aperture_pfn[first_page + i];
            if (!a->aperture[first_page + i] || pfn == 0xFFFFFFFFu)
                return FALSE;
            h = (h ^ pfn) * 16777619u;
        }
        out->first_page = first_page;
        out->byte_off = byte_off;
        out->pfn_count = pfn_count;
        out->pfn_hash = h;
        return TRUE;
    }
    return FALSE;
}

static INT g7_2d_find_local_surf(const G7_ACCEL2D_PRIV_SURF *surfs, UINT32 surf_count,
                                 UINT32 surf_id) {
    for (UINT32 k = 0u; k < surf_count; ++k) {
        if (surfs[k].surf_id == surf_id)
            return (INT)k;
    }
    return -1;
}

static BOOLEAN g7_2d_slot_matches(const G7_2D_HOST_SLOT *slot, const G7_ACCEL2D_PRIV_SURF *s,
                                  const G7_2D_SURF_PREP *prep) {
    if (!slot->in_use || slot->surf_id != s->surf_id || slot->seg != s->seg ||
        slot->base != s->base || slot->width != s->width || slot->height != s->height ||
        slot->pitch != s->pitch || slot->format != s->format)
        return FALSE;
    if (s->seg == G7_2D_SEG_APERTURE) {
        if (slot->first_page != prep->first_page || slot->page_count != prep->pfn_count ||
            slot->pfn_hash != prep->pfn_hash)
            return FALSE;
    }
    return TRUE;
}

static BOOLEAN g7_2d_preregister_surf_locked(ADAPTER *a,
                                             const G7_ACCEL2D_PRIV_SURF *s,
                                             const G7_2D_SURF_PREP *prep,
                                             UINT32 keep_surf_id) {
    if (!a || !a->accel2d || !a->accel2d_desc || !s || !prep ||
        s->seg != G7_2D_SEG_APERTURE)
        return FALSE;

    UINT32 desc_limit = ((a->accel2d_caps & G7_2D_CAP_RAM_STATUS) != 0u)
                            ? G7_2D_RAM_STATUS_OFF
                            : G7_2D_DESC_PAGE_BYTES;
    UINT32 surf_offset = sizeof(G7_2D_BATCH);
    UINT32 pfn_offset = surf_offset + sizeof(G7_2D_SURF_DESC);
    UINT32 total_bytes = pfn_offset + prep->pfn_count * 4u;
    if (total_bytes > desc_limit)
        return FALSE;

    INT hslot = g7_2d_find_slot_locked(a, s->surf_id);
    if (hslot >= 0 && !g7_2d_slot_matches(&a->accel2d_slots[hslot], s, prep)) {
        if (a->accel2d_slots[hslot].maybe_gpu_dirty && a->accel2d)
            (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU, s->surf_id);
        if (a->accel2d)
            (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER, s->surf_id);
        RtlZeroMemory(&a->accel2d_slots[hslot], sizeof(a->accel2d_slots[hslot]));
        hslot = -1;
        if (!a->accel2d)
            return FALSE;
    }

    BOOLEAN is_new_slot = FALSE;
    if (hslot < 0) {
        is_new_slot = TRUE;
        for (UINT32 i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            if (!a->accel2d_slots[i].in_use) {
                hslot = (INT)i;
                break;
            }
        }
        if (hslot < 0) {
            INT victim = -1;
            UINT64 best_lru = ~(UINT64)0;
            for (UINT32 i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                if (!a->accel2d_slots[i].in_use ||
                    a->accel2d_slots[i].surf_id == keep_surf_id)
                    continue;
                if (a->accel2d_slots[i].last_use < best_lru) {
                    best_lru = a->accel2d_slots[i].last_use;
                    victim = (INT)i;
                }
            }
            if (victim < 0)
                return FALSE;
            if (a->accel2d_slots[victim].maybe_gpu_dirty && a->accel2d)
                (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU,
                                           a->accel2d_slots[victim].surf_id);
            if (a->accel2d)
                (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER,
                                           a->accel2d_slots[victim].surf_id);
            RtlZeroMemory(&a->accel2d_slots[victim], sizeof(a->accel2d_slots[victim]));
            if (!a->accel2d)
                return FALSE;
            hslot = victim;
        }
    }

    G7_2D_SURF_DESC sd;
    RtlZeroMemory(&sd, sizeof(sd));
    sd.surf_id = s->surf_id;
    sd.width = s->width;
    sd.height = s->height;
    sd.pitch = s->pitch;
    sd.format = s->format;
    sd.seg = G7_2D_SEG_APERTURE;
    sd.pfn_count = prep->pfn_count;
    sd.pfn_offset = pfn_offset;
    sd.byte_offset = prep->byte_off;
    if (s->is_gdi && (is_new_slot || prep->gdi_cpu_changed))
        sd.flags |= G7_2D_SURF_FLAG_CPU_DIRTY;

    G7_2D_BATCH bhdr;
    RtlZeroMemory(&bhdr, sizeof(bhdr));
    bhdr.magic = G7_2D_ID;
    bhdr.abi_version = G7_2D_ABI_VERSION;
    bhdr.seq = 0u;
    bhdr.flags = 0u;
    bhdr.surf_count = 1u;
    bhdr.surf_offset = surf_offset;
    bhdr.op_count = 0u;
    bhdr.op_offset = 0u;
    bhdr.op_bytes = 0u;
    bhdr.pfn_table_offset = prep->pfn_count ? pfn_offset : 0u;
    bhdr.pfn_table_count = prep->pfn_count;
    bhdr.total_bytes = total_bytes;

    UCHAR *page = (UCHAR *)a->accel2d_desc;
    RtlCopyMemory(page, &bhdr, sizeof(bhdr));
    RtlCopyMemory(page + surf_offset, &sd, sizeof(sd));
    if (prep->pfn_count > 0u) {
        RtlCopyMemory(page + pfn_offset, a->aperture_pfn + prep->first_page,
                      (SIZE_T)prep->pfn_count * sizeof(UINT32));
    }
    KeMemoryBarrier();

    UINT32 err = g7_2d_sync_op_locked(a, G7_2D_SYNC_REGISTER, 0u);
    if (err != G7_2D_OK) {
        if (is_new_slot && a->accel2d)
            (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER, s->surf_id);
        return FALSE;
    }

    G7_2D_HOST_SLOT *hs = &a->accel2d_slots[hslot];
    hs->in_use = TRUE;
    hs->surf_id = s->surf_id;
    hs->seg = G7_2D_SEG_APERTURE;
    hs->base = s->base;
    hs->first_page = prep->first_page;
    hs->page_count = prep->pfn_count;
    hs->width = s->width;
    hs->height = s->height;
    hs->pitch = s->pitch;
    hs->format = s->format;
    hs->pfn_hash = prep->pfn_hash;
    hs->last_use = ++a->accel2d_lru;
    if (s->is_gdi && prep->gdi_hash_computed) {
        hs->gdi_hash_lo = prep->gdi_hash_lo;
        hs->gdi_hash_hi = prep->gdi_hash_hi;
        hs->gdi_hash_valid = TRUE;
    }
    if (is_new_slot || (s->is_gdi && prep->gdi_cpu_changed))
        hs->maybe_gpu_dirty = FALSE;
    return TRUE;
}

static BOOLEAN g7_2d_exec_ops(ADAPTER *a,
                              const G7_ACCEL2D_PRIV_SURF *surfs, UINT32 surf_count,
                              const UCHAR *ops, UINT32 op_count, UINT32 op_bytes,
                              BOOLEAN force_sync_vram) {
    if (!a || !a->accel2d || !a->accel2d_desc || !a->regs ||
        surf_count == 0u || surf_count > G7_2D_MAX_SURFACES ||
        op_count == 0u || op_count > G7_2D_MAX_BATCH_OPS || op_bytes == 0u)
        return FALSE;

    KIRQL old_irql;
    KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
    if (!a->accel2d || !a->accel2d_desc || !a->regs) {
        KeReleaseSpinLock(&a->accel2d_lock, old_irql);
        return FALSE;
    }

    G7_2D_SURF_PREP prep[G7_2D_MAX_SURFACES];
    for (UINT32 k = 0u; k < surf_count; ++k) {
        if (!g7_2d_prepare_surf(a, &surfs[k], &prep[k])) {
            KeReleaseSpinLock(&a->accel2d_lock, old_irql);
            return FALSE;
        }
        /* For live Win32k GDI redirection surfaces (ExistingSysMem), hash guest RAM
         * once per batch with a 128-bit exact QWORD fingerprint so static windows
         * during 120 Hz DWM drag skip redundant 4+ MiB DMA uploads while any real
         * GDI repaint (even 1 pixel) is detected immediately. */
        if (surfs[k].is_gdi && surfs[k].seg == G7_2D_SEG_APERTURE) {
            g7_2d_hash_pages((uint8_t *const *)a->aperture,
                             prep[k].first_page, prep[k].byte_off, prep[k].total_bytes,
                             &prep[k].gdi_hash_lo, &prep[k].gdi_hash_hi);
            prep[k].gdi_hash_computed = TRUE;
            INT hslot = g7_2d_find_slot_locked(a, surfs[k].surf_id);
            if (hslot >= 0 &&
                g7_2d_slot_matches(&a->accel2d_slots[hslot], &surfs[k], &prep[k]) &&
                a->accel2d_slots[hslot].gdi_hash_valid &&
                a->accel2d_slots[hslot].gdi_hash_lo == prep[k].gdi_hash_lo &&
                a->accel2d_slots[hslot].gdi_hash_hi == prep[k].gdi_hash_hi) {
                prep[k].gdi_cpu_changed = FALSE;
            } else {
                prep[k].gdi_cpu_changed = TRUE;
            }
        }
    }

    UINT32 op_idx = 0u;
    UINT32 op_off = 0u;
    BOOLEAN all_ok = TRUE;
    ULONG live_caps = a->accel2d_caps;
    if ((live_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u) {
        live_caps = G7_2D_READ(a, G7_2D_REG_CAPS);
        a->accel2d_caps = live_caps;
    }
    BOOLEAN zerocopy_primary =
        (!force_sync_vram && (live_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u)
            ? TRUE
            : FALSE;
    BOOLEAN use_ram_status =
        ((live_caps & G7_2D_CAP_RAM_STATUS) != 0u && a->accel2d_desc != NULL)
            ? TRUE
            : FALSE;
    UINT32 desc_limit = use_ram_status ? G7_2D_RAM_STATUS_OFF : G7_2D_DESC_PAGE_BYTES;

    while (op_idx < op_count) {
        /* Greedily pack the longest prefix of ops fitting in 64 KiB desc page & 64 MiB pool. */
        UINT32 sub_start_off = op_off;
        UINT32 sub_op_cnt = 0u;
        UINT32 sub_op_bytes = 0u;
        UINT64 touched_mask = 0ull;
        UINT64 dst_mask = 0ull;
        UINT32 desc_cnt = 0u;
        UINT32 pfn_cnt_total = 0u;
        UINT32 pool_bytes_total = 0u;
        UINT64 send_desc_mask = 0ull;
        UINT64 prereg_mask = 0ull;

        while (op_idx < op_count && sub_op_cnt < G7_2D_MAX_BATCH_OPS) {
            if (op_bytes - op_off < sizeof(G7_2D_OP_HDR)) {
                all_ok = FALSE;
                break;
            }
            const G7_2D_OP_HDR *oh = (const G7_2D_OP_HDR *)(ops + op_off);
            if (oh->size_bytes < sizeof(G7_2D_OP_HDR) || (oh->size_bytes & 15u) != 0u ||
                oh->size_bytes > op_bytes - op_off) {
                all_ok = FALSE;
                break;
            }

            INT dst_k = g7_2d_find_local_surf(surfs, surf_count, oh->dst_surf_id);
            INT src_k = (oh->src_surf_id != 0u)
                            ? g7_2d_find_local_surf(surfs, surf_count, oh->src_surf_id)
                            : -1;
            if (dst_k < 0 || (oh->src_surf_id != 0u && src_k < 0)) {
                all_ok = FALSE;
                break;
            }

            UINT64 add_mask = (1ull << (UINT32)dst_k);
            if (src_k >= 0)
                add_mask |= (1ull << (UINT32)src_k);

            UINT32 add_desc = 0u;
            UINT32 add_pfns = 0u;
            UINT32 add_pool = 0u;
            UINT64 add_send = 0ull;

            for (UINT32 pass = 0u; pass < 2u; ++pass) {
                INT k = (pass == 0u) ? dst_k : src_k;
                if (k < 0 || (pass == 1u && src_k == dst_k))
                    continue;
                UINT64 bit = 1ull << (UINT32)k;
                BOOLEAN is_new_in_sub = ((touched_mask & bit) == 0ull) ? TRUE : FALSE;
                if (is_new_in_sub)
                    add_pool += prep[k].pool_bytes;
                BOOLEAN live_cpu =
                    ((surfs[k].is_gdi && prep[k].gdi_cpu_changed) ||
                     (surfs[k].seg == G7_2D_SEG_VRAM && !zerocopy_primary))
                        ? TRUE
                        : FALSE;
                BOOLEAN need_sync_after =
                    (pass == 0u &&
                     (surfs[k].is_gdi ||
                      (surfs[k].seg == G7_2D_SEG_VRAM && !zerocopy_primary)))
                        ? TRUE
                        : FALSE;
                INT hslot = g7_2d_find_slot_locked(a, surfs[k].surf_id);
                BOOLEAN matches = (hslot >= 0 &&
                                   g7_2d_slot_matches(&a->accel2d_slots[hslot], &surfs[k], &prep[k]))
                                      ? TRUE
                                      : FALSE;
                BOOLEAN prereg_done = ((prereg_mask & bit) != 0ull) ? TRUE : FALSE;
                if ((!matches || (live_cpu && !prereg_done) || need_sync_after) &&
                    ((send_desc_mask | add_send) & bit) == 0ull) {
                    add_send |= bit;
                    add_desc++;
                    if (surfs[k].seg == G7_2D_SEG_APERTURE)
                        add_pfns += prep[k].pfn_count;
                }
            }

            UINT32 cand_op_bytes = sub_op_bytes + oh->size_bytes;
            UINT32 cand_desc_cnt = desc_cnt + add_desc;
            UINT32 cand_pfns = pfn_cnt_total + add_pfns;
            UINT32 cand_pool = pool_bytes_total + add_pool;
            UINT64 cand_bytes = (UINT64)sizeof(G7_2D_BATCH) + (UINT64)cand_op_bytes +
                                (UINT64)cand_desc_cnt * (UINT64)sizeof(G7_2D_SURF_DESC) +
                                (UINT64)cand_pfns * 4ull;

            if (cand_bytes > desc_limit || cand_pool > G7_2D_POOL_BYTES) {
                /* Two large Aperture surfaces (up to 8193 PFNs each = 65544 B) can
                 * overflow the 64 KiB desc page when both descriptors are emitted in
                 * one op. Pre-register src via G7_2D_SYNC_REGISTER and retry once. */
                if (sub_op_cnt == 0u && cand_pool <= G7_2D_POOL_BYTES &&
                    cand_bytes > desc_limit && src_k >= 0 && src_k != dst_k &&
                    surfs[src_k].seg == G7_2D_SEG_APERTURE &&
                    (add_send & (1ull << (UINT32)src_k)) != 0ull &&
                    (prereg_mask & (1ull << (UINT32)src_k)) == 0ull) {
                    if (g7_2d_preregister_surf_locked(a, &surfs[src_k], &prep[src_k],
                                                      surfs[dst_k].surf_id)) {
                        prereg_mask |= (1ull << (UINT32)src_k);
                        prep[src_k].gdi_cpu_changed = FALSE;
                        continue;
                    }
                }
                if (sub_op_cnt == 0u) {
                    all_ok = FALSE;
                }
                break;
            }

            touched_mask |= add_mask;
            dst_mask |= (1ull << (UINT32)dst_k);
            send_desc_mask |= add_send;
            desc_cnt = cand_desc_cnt;
            pfn_cnt_total = cand_pfns;
            pool_bytes_total = cand_pool;
            sub_op_bytes = cand_op_bytes;
            sub_op_cnt++;
            op_off += oh->size_bytes;
            op_idx++;
        }

        if (!all_ok || sub_op_cnt == 0u) {
            all_ok = FALSE;
            break;
        }

        /* Ensure host surface table (64 slots max) has space for all new/changed surfaces. */
        BOOLEAN pinned[G7_2D_MAX_SURFACES];
        RtlZeroMemory(pinned, sizeof(pinned));
        UINT32 need_new = 0u;
        UINT32 used_slots = 0u;
        for (UINT32 i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            if (a->accel2d_slots[i].in_use)
                used_slots++;
        }
        for (UINT32 k = 0u; k < surf_count; ++k) {
            if ((touched_mask & (1ull << k)) == 0ull)
                continue;
            INT hslot = g7_2d_find_slot_locked(a, surfs[k].surf_id);
            if (hslot >= 0) {
                if (!g7_2d_slot_matches(&a->accel2d_slots[hslot], &surfs[k], &prep[k])) {
                    if (a->accel2d_slots[hslot].maybe_gpu_dirty && a->accel2d)
                        (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU, surfs[k].surf_id);
                    if (a->accel2d)
                        (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER, surfs[k].surf_id);
                    RtlZeroMemory(&a->accel2d_slots[hslot], sizeof(a->accel2d_slots[hslot]));
                    used_slots--;
                    need_new++;
                    send_desc_mask |= (1ull << k);
                } else {
                    pinned[hslot] = TRUE;
                }
            } else {
                need_new++;
            }
        }
        if (!a->accel2d) {
            all_ok = FALSE;
            break;
        }

        while (used_slots + need_new > G7_2D_MAX_SURFACES) {
            INT victim = -1;
            UINT64 best_lru = ~(UINT64)0;
            for (UINT32 i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                if (!a->accel2d_slots[i].in_use || pinned[i])
                    continue;
                if (a->accel2d_slots[i].last_use < best_lru) {
                    best_lru = a->accel2d_slots[i].last_use;
                    victim = (INT)i;
                }
            }
            if (victim < 0) {
                all_ok = FALSE;
                break;
            }
            if (a->accel2d_slots[victim].maybe_gpu_dirty && a->accel2d)
                (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU, a->accel2d_slots[victim].surf_id);
            if (a->accel2d)
                (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER,
                                           a->accel2d_slots[victim].surf_id);
            RtlZeroMemory(&a->accel2d_slots[victim], sizeof(a->accel2d_slots[victim]));
            used_slots--;
            if (!a->accel2d) {
                all_ok = FALSE;
                break;
            }
        }
        if (!all_ok)
            break;

        /* Recount descriptors/PFNs in case a changed slot was added to send_desc_mask. */
        desc_cnt = 0u;
        pfn_cnt_total = 0u;
        for (UINT32 k = 0u; k < surf_count; ++k) {
            if ((send_desc_mask & (1ull << k)) == 0ull)
                continue;
            desc_cnt++;
            if (surfs[k].seg == G7_2D_SEG_APERTURE)
                pfn_cnt_total += prep[k].pfn_count;
        }
        UINT32 op_offset = sizeof(G7_2D_BATCH);
        UINT32 surf_offset = op_offset + sub_op_bytes;
        UINT32 pfn_offset = surf_offset + desc_cnt * sizeof(G7_2D_SURF_DESC);
        UINT32 total_bytes = pfn_offset + pfn_cnt_total * 4u;
        if (total_bytes > desc_limit) {
            all_ok = FALSE;
            break;
        }

        UCHAR *page = (UCHAR *)a->accel2d_desc;
        RtlCopyMemory(page + op_offset, ops + sub_start_off, sub_op_bytes);

        G7_2D_SURF_DESC *sd_out = (G7_2D_SURF_DESC *)(page + surf_offset);
        UINT32 *pfn_out = (UINT32 *)(page + pfn_offset);
        UINT32 sd_i = 0u;
        UINT32 pfn_cursor = 0u;
        for (UINT32 k = 0u; k < surf_count; ++k) {
            if ((send_desc_mask & (1ull << k)) == 0ull)
                continue;
            G7_2D_SURF_DESC sd;
            RtlZeroMemory(&sd, sizeof(sd));
            sd.surf_id = surfs[k].surf_id;
            sd.width = surfs[k].width;
            sd.height = surfs[k].height;
            sd.pitch = surfs[k].pitch;
            sd.format = surfs[k].format;
            sd.seg = surfs[k].seg;
            if (surfs[k].seg == G7_2D_SEG_VRAM) {
                INT cur_slot = g7_2d_find_slot_locked(a, surfs[k].surf_id);
                BOOLEAN already_gpu_dirty =
                    (cur_slot >= 0 && a->accel2d_slots[cur_slot].maybe_gpu_dirty) ? TRUE : FALSE;
                sd.pfn_count = 0u;
                sd.pfn_offset = surfs[k].base;
                sd.byte_offset = 0u;
                /* Win32k/GDI can paint Primary VRAM directly on CPU; refresh before sub-rect ops
                 * when not already GPU-authoritative, and omit SYNC_AFTER on Primary VRAM draws
                 * when firmware advertises G7_2D_CAP_ZEROCOPY_SCANOUT (GDI keeps SYNC_AFTER). */
                if (!already_gpu_dirty)
                    sd.flags |= G7_2D_SURF_FLAG_CPU_DIRTY;
                if ((dst_mask & (1ull << k)) != 0ull && !zerocopy_primary)
                    sd.flags |= G7_2D_SURF_FLAG_SYNC_AFTER;
            } else {
                sd.pfn_count = prep[k].pfn_count;
                sd.pfn_offset = pfn_offset + pfn_cursor * 4u;
                sd.byte_offset = prep[k].byte_off;
                /* Win32k GDI redirection surfaces (ExistingSysMem) are updated directly by CPU
                 * FillRect/BitBlt without UMD Lock/Unlock: upload when the 128-bit content hash
                 * changed (or surface is newly registered), and always sync GPU writes back. */
                if (surfs[k].is_gdi) {
                    if (prep[k].gdi_cpu_changed ||
                        g7_2d_find_slot_locked(a, surfs[k].surf_id) < 0)
                        sd.flags |= G7_2D_SURF_FLAG_CPU_DIRTY;
                    if ((dst_mask & (1ull << k)) != 0ull)
                        sd.flags |= G7_2D_SURF_FLAG_SYNC_AFTER;
                }
                RtlCopyMemory(pfn_out + pfn_cursor, a->aperture_pfn + prep[k].first_page,
                              (SIZE_T)prep[k].pfn_count * sizeof(UINT32));
                pfn_cursor += prep[k].pfn_count;
            }
            sd_out[sd_i++] = sd;
        }

        ULONG cur_done = use_ram_status ? a->accel2d_seq : G7_2D_READ(a, G7_2D_REG_DONE_SEQ);
        UINT32 next_seq = (UINT32)cur_done + 1u;
        if (next_seq == 0u)
            next_seq = 1u;

        G7_2D_BATCH bhdr;
        RtlZeroMemory(&bhdr, sizeof(bhdr));
        bhdr.magic = G7_2D_ID;
        bhdr.abi_version = G7_2D_ABI_VERSION;
        bhdr.seq = next_seq;
        bhdr.flags = 0u;
        bhdr.surf_count = desc_cnt;
        bhdr.surf_offset = desc_cnt ? surf_offset : 0u;
        bhdr.op_count = sub_op_cnt;
        bhdr.op_offset = op_offset;
        bhdr.op_bytes = sub_op_bytes;
        bhdr.pfn_table_offset = pfn_cnt_total ? pfn_offset : 0u;
        bhdr.pfn_table_count = pfn_cnt_total;
        bhdr.total_bytes = total_bytes;
        RtlCopyMemory(page, &bhdr, sizeof(bhdr));

        volatile UINT32 *ram_done_p = use_ram_status
            ? (volatile UINT32 *)(page + G7_2D_RAM_STATUS_OFF + 0u)
            : NULL;
        volatile UINT32 *ram_stat_p = use_ram_status
            ? (volatile UINT32 *)(page + G7_2D_RAM_STATUS_OFF + 4u)
            : NULL;
        volatile UINT32 *ram_err_p = use_ram_status
            ? (volatile UINT32 *)(page + G7_2D_RAM_STATUS_OFF + 8u)
            : NULL;
        if (use_ram_status) {
            *ram_stat_p = G7_2D_STATUS_PENDING;
            *ram_err_p = 0u;
        }

        KeMemoryBarrier();
        G7_2D_WRITE(a, G7_2D_REG_SUBMIT_SEQ, next_seq);
        KeMemoryBarrier();

        BOOLEAN retired = FALSE;
        ULONGLONG deadline = KeQueryInterruptTime() + 50000000ULL; /* 5s max */
        for (UINT spin = 0u; spin < 20000000u; ++spin) {
            /* Producer commits (LastErr, DoneSeq) before releasing Status=IDLE;
             * poll RAM status trailer (or BAR2 STATUS on legacy firmware) first
             * so SMP APs never observe stale DONE_SEQ with IDLE and zero HWMMU
             * BAR2 traps occur while spinning. */
            ULONG st = use_ram_status ? (ULONG)(*ram_stat_p) : G7_2D_READ(a, G7_2D_REG_STATUS);
            if (st == G7_2D_STATUS_FAULT || st == G7_2D_STATUS_DISABLED) {
                if (use_ram_status)
                    st = G7_2D_READ(a, G7_2D_REG_STATUS);
                if (st == G7_2D_STATUS_FAULT || st == G7_2D_STATUS_DISABLED) {
                    g7_2d_latch_fault_locked(a);
                    break;
                }
            }
            if (st != G7_2D_STATUS_PENDING && st != G7_2D_STATUS_BUSY) {
                KeMemoryBarrier();
                ULONG done = use_ram_status ? (ULONG)(*ram_done_p)
                                            : G7_2D_READ(a, G7_2D_REG_DONE_SEQ);
                if (done == next_seq) {
                    retired = TRUE;
                } else {
                    if (use_ram_status) {
                        ULONG bar_done = G7_2D_READ(a, G7_2D_REG_DONE_SEQ);
                        if (bar_done == next_seq) {
                            retired = TRUE;
                            break;
                        }
                        a->accel2d_seq = bar_done;
                    }
                    ULONG err = use_ram_status ? G7_2D_READ(a, G7_2D_REG_LAST_ERR)
                                               : G7_2D_READ(a, G7_2D_REG_LAST_ERR);
                    if (err == G7_2D_ERR_GPU_FAULT || err == G7_2D_ERR_GPU_TIMEOUT ||
                        err == G7_2D_ERR_GPU_SUBMIT)
                        g7_2d_latch_fault_locked(a);
                }
                break;
            }
            if ((spin & 255u) == 255u) {
                if (KeQueryInterruptTime() >= deadline) {
                    if (use_ram_status)
                        a->accel2d_seq = G7_2D_READ(a, G7_2D_REG_DONE_SEQ);
                    g7_2d_latch_fault_locked(a);
                    break;
                }
                KeStallExecutionProcessor(10);
            }
            g7_2d_pause();
        }

        if (!retired) {
            /* If the host/firmware batch failed non-fatally (e.g. G7_2D_ERR_POOL_FULL)
             * after register_surfaces_from_batch() inserted new surf_ids, unregister
             * any newly-sent surf_id absent from a->accel2d_slots[] so host slots
             * cannot leak across failed batches. */
            if (a->accel2d) {
                for (UINT32 k = 0u; k < surf_count; ++k) {
                    if ((send_desc_mask & (1ull << k)) == 0ull)
                        continue;
                    if (g7_2d_find_slot_locked(a, surfs[k].surf_id) < 0)
                        (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER, surfs[k].surf_id);
                }
            }
            all_ok = FALSE;
            break;
        }

        a->accel2d_seq = next_seq;
        for (UINT32 k = 0u; k < surf_count; ++k) {
            if ((touched_mask & (1ull << k)) == 0ull)
                continue;
            INT hslot = g7_2d_find_slot_locked(a, surfs[k].surf_id);
            if (hslot < 0) {
                for (UINT32 i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                    if (!a->accel2d_slots[i].in_use) {
                        hslot = (INT)i;
                        break;
                    }
                }
            }
            if (hslot >= 0) {
                G7_2D_HOST_SLOT *hs = &a->accel2d_slots[hslot];
                hs->in_use = TRUE;
                hs->surf_id = surfs[k].surf_id;
                hs->seg = surfs[k].seg;
                hs->base = surfs[k].base;
                hs->first_page = (surfs[k].seg == G7_2D_SEG_APERTURE) ? prep[k].first_page : 0u;
                hs->page_count = (surfs[k].seg == G7_2D_SEG_APERTURE)
                                     ? prep[k].pfn_count
                                     : (surfs[k].height * surfs[k].pitch);
                hs->width = surfs[k].width;
                hs->height = surfs[k].height;
                hs->pitch = surfs[k].pitch;
                hs->format = surfs[k].format;
                hs->pfn_hash = prep[k].pfn_hash;
                hs->last_use = ++a->accel2d_lru;
                if ((dst_mask & (1ull << k)) != 0ull) {
                    BOOLEAN synced_after =
                        (surfs[k].is_gdi ||
                         (surfs[k].seg == G7_2D_SEG_VRAM && !zerocopy_primary))
                            ? TRUE
                            : FALSE;
                    hs->maybe_gpu_dirty = synced_after ? FALSE : TRUE;
                    if (surfs[k].is_gdi && surfs[k].seg == G7_2D_SEG_APERTURE) {
                        /* GPU wrote and synced back to guest RAM: refresh baseline hash. */
                        g7_2d_hash_pages((uint8_t *const *)a->aperture,
                                         prep[k].first_page, prep[k].byte_off, prep[k].total_bytes,
                                         &hs->gdi_hash_lo, &hs->gdi_hash_hi);
                        hs->gdi_hash_valid = TRUE;
                        prep[k].gdi_hash_lo = hs->gdi_hash_lo;
                        prep[k].gdi_hash_hi = hs->gdi_hash_hi;
                        prep[k].gdi_cpu_changed = FALSE;
                    }
                } else if (surfs[k].is_gdi && prep[k].gdi_hash_computed) {
                    hs->gdi_hash_lo = prep[k].gdi_hash_lo;
                    hs->gdi_hash_hi = prep[k].gdi_hash_hi;
                    hs->gdi_hash_valid = TRUE;
                    prep[k].gdi_cpu_changed = FALSE;
                }
            }
        }
    }

    KeReleaseSpinLock(&a->accel2d_lock, old_irql);
    return all_ok;
}

static BOOLEAN g7_2d_exec_batch_blt(ADAPTER *a, const BATCH *batch) {
    if (!a->accel2d || !batch || batch->count == 0u || batch->count > RTL_NUMBER_OF(batch->rects) ||
        batch->raster.OpCode != 0u || batch->flip ||
        batch->src_surf_id == 0u || batch->dst_surf_id == 0u ||
        batch->src_fmt == 0u || batch->dst_fmt == 0u ||
        (batch->src_seg != 1u && batch->src_seg != 2u) ||
        (batch->dst_seg != 1u && batch->dst_seg != 2u))
        return FALSE;

    for (UINT i = 0u; i < batch->count; ++i) {
        if (batch->rects[i].fill)
            return FALSE;
    }

    G7_ACCEL2D_PRIV_SURF surfs[2];
    RtlZeroMemory(surfs, sizeof(surfs));
    UINT32 surf_count = 0u;
    surfs[0].surf_id = batch->src_surf_id;
    surfs[0].width = batch->src_w;
    surfs[0].height = batch->src_h;
    surfs[0].pitch = batch->src_pitch;
    surfs[0].format = batch->src_fmt;
    surfs[0].seg = batch->src_seg;
    surfs[0].base = batch->src_base;
    surfs[0].is_dst = (batch->src_surf_id == batch->dst_surf_id) ? 1u : 0u;
    surfs[0].is_gdi = batch->src_is_gdi;
    surf_count = 1u;
    if (batch->dst_surf_id != batch->src_surf_id) {
        surfs[1].surf_id = batch->dst_surf_id;
        surfs[1].width = batch->dst_w;
        surfs[1].height = batch->dst_h;
        surfs[1].pitch = batch->dst_pitch;
        surfs[1].format = batch->dst_fmt;
        surfs[1].seg = batch->dst_seg;
        surfs[1].base = batch->dst_base;
        surfs[1].is_dst = 1u;
        surfs[1].is_gdi = batch->dst_is_gdi;
        surf_count = 2u;
    }

    /* Convert rects in small chunks (64 * 64B = 4 KiB -> keep stack tiny: 16 rects = 1 KiB). */
    G7_2D_CMD_BLT cmds[16];
    UINT done = 0u;
    while (done < batch->count) {
        UINT chunk = batch->count - done;
        if (chunk > RTL_NUMBER_OF(cmds))
            chunk = RTL_NUMBER_OF(cmds);
        for (UINT i = 0u; i < chunk; ++i) {
            const BLIT *b = &batch->rects[done + i];
            if (!b->width || !b->height || !b->src_pitch || !b->dst_pitch)
                return FALSE;
            UINT32 sx = (b->src % b->src_pitch) / 4u;
            UINT32 sy = b->src / b->src_pitch;
            UINT32 dx = (b->dst % b->dst_pitch) / 4u;
            UINT32 dy = b->dst / b->dst_pitch;
            if ((UINT64)sx + b->width > batch->src_w || (UINT64)sy + b->height > batch->src_h ||
                (UINT64)dx + b->width > batch->dst_w || (UINT64)dy + b->height > batch->dst_h)
                return FALSE;
            if (batch->src_surf_id == batch->dst_surf_id &&
                (UINT64)b->width * (UINT64)b->height * 4u > G7_2D_SCRATCH_BYTES)
                return FALSE;

            G7_2D_CMD_BLT *c = &cmds[i];
            RtlZeroMemory(c, sizeof(*c));
            c->hdr.opcode = G7_2D_OP_BLT;
            c->hdr.size_bytes = sizeof(*c);
            c->hdr.flags = 0u;
            if (batch->src_fmt == G7_2D_FMT_X8R8G8B8)
                c->hdr.flags |= G7_2D_BLT_SRC_XRGB;
            if (batch->dst_fmt == G7_2D_FMT_X8R8G8B8)
                c->hdr.flags |= G7_2D_BLT_DST_XRGB;
            if (b->force_opaque)
                c->hdr.flags |= G7_2D_BLT_FORCE_OPAQUE;
            c->hdr.src_surf_id = batch->src_surf_id;
            c->hdr.dst_surf_id = batch->dst_surf_id;
            c->src_rect.left = (INT32)sx;
            c->src_rect.top = (INT32)sy;
            c->src_rect.right = (INT32)(sx + b->width);
            c->src_rect.bottom = (INT32)(sy + b->height);
            c->dst_rect.left = (INT32)dx;
            c->dst_rect.top = (INT32)dy;
            c->dst_rect.right = (INT32)(dx + b->width);
            c->dst_rect.bottom = (INT32)(dy + b->height);
            c->clip_rect = c->dst_rect;
        }
        if (!g7_2d_exec_ops(a, surfs, surf_count, (const UCHAR *)cmds, chunk,
                            chunk * (UINT32)sizeof(G7_2D_CMD_BLT), batch->sync_vram_dst))
            return FALSE;
        done += chunk;
    }
    return TRUE;
}
#endif

static NTSTATUS G7SubmitCommand(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_SUBMITCOMMAND q) {
    ADAPTER *a = ctx;
    trace("Submit", q->Flags.Value);
    if (!q->Flags.NullRendering && !q->Flags.Paging) {
#ifdef G7_LAB_TRIANGLE
        UINT priv_off = q->DmaBufferPrivateDataSubmissionStartOffset;
        if (!q->pDmaBufferPrivateData || priv_off > q->DmaBufferPrivateDataSize ||
            q->DmaBufferPrivateDataSize - priv_off < sizeof(BATCH))
            return STATUS_NOT_SUPPORTED;
        const UCHAR *priv_ptr = (const UCHAR *)q->pDmaBufferPrivateData + priv_off;
        if (*(const UINT32 *)priv_ptr == G7_PRIV_MAGIC_RENDER3D) {
            if (q->DmaBufferPrivateDataSize - priv_off < sizeof(G7_RENDER3D_PRIV))
                return STATUS_INVALID_PARAMETER;
            (void)g7_3d_submit(a, (const G7_RENDER3D_PRIV *)priv_ptr);
            return finish(a, q->SubmissionFenceId, FALSE);
        }
        if (*(const UINT32 *)priv_ptr == G7_PRIV_MAGIC_ACCEL2D) {
            if (q->DmaBufferPrivateDataSize - priv_off < sizeof(G7_ACCEL2D_PRIV))
                return STATUS_INVALID_PARAMETER;
            const G7_ACCEL2D_PRIV *priv = (const G7_ACCEL2D_PRIV *)priv_ptr;
            if (a->render3d && (a->render3d_caps & G7_3D_CAP_SHARED_VM_WITH_2D) == 0u) {
                for (UINT32 k = 0u; k < priv->surf_count; ++k) {
                    BOOLEAN synced = FALSE;
                    (void)g7_3d_sync_read(a, priv->surfs[k].surf_id, &synced);
                    if (synced && a->accel2d)
                        (void)g7_2d_mark_cpu_dirty(a, priv->surfs[k].surf_id);
                }
            }
            (void)g7_2d_exec_ops(a, priv->surfs, priv->surf_count, priv->ops, priv->op_count,
                                 priv->op_bytes, FALSE);
            return finish(a, q->SubmissionFenceId, FALSE);
        }
        const BATCH *batch = (const BATCH *)priv_ptr;
        if (batch->flip) {
            if (a->render3d && batch->src_surf_id != 0u)
                (void)g7_3d_sync_read(a, batch->src_surf_id, NULL);
            if (a->accel2d && batch->src_surf_id != 0u &&
                !(batch->flip_segment == 1 &&
                  (a->accel2d_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u))
                (void)g7_2d_sync_read(a, batch->src_surf_id);
            UINT src_base = batch->src_base;
            if (batch->flip_segment == 1) {
                UINT cw = WIDTH;
                UINT stride = a->cur_stride ? a->cur_stride : g7_primary_stride(cw);
                UINT stride_px = stride / 4u;
                UINT frame_bytes = stride * HEIGHT;
                if ((src_base & 3u) || !cw || frame_bytes > a->bytes ||
                    src_base > a->bytes - frame_bytes ||
                    (src_base / 4u) / stride_px > 0xFFFFu)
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
        if (a->render3d && (a->render3d_caps & G7_3D_CAP_SHARED_VM_WITH_2D) == 0u) {
            BOOLEAN s_sync = FALSE, d_sync = FALSE;
            if (batch->src_surf_id != 0u)
                (void)g7_3d_sync_read(a, batch->src_surf_id, &s_sync);
            if (batch->dst_surf_id != 0u && batch->dst_surf_id != batch->src_surf_id)
                (void)g7_3d_sync_read(a, batch->dst_surf_id, &d_sync);
            if (s_sync && a->accel2d)
                (void)g7_2d_mark_cpu_dirty(a, batch->src_surf_id);
            if (d_sync && a->accel2d)
                (void)g7_2d_mark_cpu_dirty(a, batch->dst_surf_id);
        }
        if (a->accel2d && g7_2d_exec_batch_blt(a, batch))
            return finish(a, q->SubmissionFenceId, FALSE);
        if (a->render3d) {
            if (batch->src_surf_id != 0u)
                (void)g7_3d_sync_read(a, batch->src_surf_id, NULL);
            if (batch->dst_surf_id != 0u && batch->dst_surf_id != batch->src_surf_id)
                (void)g7_3d_sync_read(a, batch->dst_surf_id, NULL);
        }
        if (a->accel2d) {
            if (batch->src_surf_id != 0u)
                (void)g7_2d_sync_read(a, batch->src_surf_id);
            if (batch->dst_surf_id != 0u && batch->dst_surf_id != batch->src_surf_id)
                (void)g7_2d_sync_read(a, batch->dst_surf_id);
        }
        NTSTATUS s = blit(a, batch);
        if (!NT_SUCCESS(s))
            return s;
        if (a->render3d && batch->dst_surf_id != 0u)
            (void)g7_3d_mark_cpu_dirty(a, batch->dst_surf_id);
        if (a->accel2d && batch->dst_surf_id != 0u)
            (void)g7_2d_mark_cpu_dirty(a, batch->dst_surf_id);
#else
        if (!q->pDmaBufferPrivateData || q->DmaBufferPrivateDataSize < sizeof(BATCH))
            return STATUS_NOT_SUPPORTED;
        NTSTATUS s = blit(a, q->pDmaBufferPrivateData);
        if (!NT_SUCCESS(s))
            return s;
#endif
    }
    return finish(a, q->SubmissionFenceId, FALSE);
}
static NTSTATUS G7PreemptCommand(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_PREEMPTCOMMAND q) {
    trace("Preempt", q->PreemptionFenceId);
    return finish(ctx, q->PreemptionFenceId, TRUE);
}
