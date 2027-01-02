/* Video-memory manager allocations and synchronous transfers. */
typedef struct {
    UINT type, width, height, pitch, usage;
    D3DDDIFORMAT format;
    D3DDDI_RATIONAL refresh;
} SURFACE;
#ifdef G7_LAB_TRIANGLE
#define G7_ALLOC_MAGIC 0x41323747u /* 'G72A' */
typedef struct {
    SURFACE s;
    UINT32  magic;
    UINT32  surf_id;
    UINT32  byte_size;
} G7_ALLOC;
C_ASSERT(FIELD_OFFSET(G7_ALLOC, s) == 0);
C_ASSERT(FIELD_OFFSET(G7_ALLOC, magic) == 32);
C_ASSERT(FIELD_OFFSET(G7_ALLOC, surf_id) == 36);
static UINT32 g7_next_surf_id(ADAPTER *a) {
    for (;;) {
        UINT32 id = (UINT32)InterlockedIncrement(&a->next_surf_id);
        if (id != 0u && id != 0xFFFFFFFFu)
            return id;
    }
}
#endif
static BOOLEAN valid_surface(const SURFACE *s) {
#ifdef G7_LAB_TRIANGLE
    if (s->type == G7_KMD_STDALLOC_3D_APERTURE) {
        if (!s->width || !s->height || !s->pitch ||
            !s->usage || s->usage > 64u * 1024 * 1024)
            return FALSE;
        return TRUE;
    }
#endif
    if (s->type < 1 || s->type > 4 || !s->width || s->width > 4096 || !s->height ||
        s->height > 4096)
        return FALSE;
    if (s->format != D3DDDIFMT_X8R8G8B8 && s->format != D3DDDIFMT_A8R8G8B8)
        return FALSE;
    BOOLEAN pitch_ok = (s->pitch == s->width * 4u) ? TRUE : FALSE;
    if (!pitch_ok && s->type == D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE)
        pitch_ok = (s->pitch == g7_primary_stride(s->width)) ? TRUE : FALSE;
    return pitch_ok && (UINT64)s->height * s->pitch <= 64u * 1024 * 1024;
}
static NTSTATUS
G7GetStandardAllocationDriverData(IN_CONST_HANDLE ctx,
                                  INOUT_PDXGKARG_GETSTANDARDALLOCATIONDRIVERDATA q) {
    SURFACE s = {.type = q->StandardAllocationType};
    trace("Standard", s.type);
    if (!q->pAllocationPrivateDriverData) {
        q->AllocationPrivateDriverDataSize = sizeof(s);
        q->ResourcePrivateDriverDataSize = 0;
        return STATUS_SUCCESS;
    }
    if (q->AllocationPrivateDriverDataSize < sizeof(s))
        return STATUS_BUFFER_TOO_SMALL;
    if (!q->pCreateSharedPrimarySurfaceData)
        return STATUS_INVALID_PARAMETER;
    switch (s.type) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE: {
        D3DKMDT_SHAREDPRIMARYSURFACEDATA *p = q->pCreateSharedPrimarySurfaceData;
        s.width = p->Width;
        s.height = p->Height;
        s.format = p->Format;
        s.refresh = p->RefreshRate;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE: {
        D3DKMDT_SHADOWSURFACEDATA *p = q->pCreateShadowSurfaceData;
        s.width = p->Width;
        s.height = p->Height;
        s.format = p->Format;
        p->Pitch = s.width * 4;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE: {
        D3DKMDT_STAGINGSURFACEDATA *p = q->pCreateStagingSurfaceData;
        s.width = p->Width;
        s.height = p->Height;
        s.format = D3DDDIFMT_X8R8G8B8;
        p->Pitch = s.width * 4;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE: {
        D3DKMDT_GDISURFACEDATA *p = q->pCreateGdiSurfaceData;
        s.width = p->Width;
        s.height = p->Height;
        s.format = p->Format;
        p->Pitch = s.width * 4;
        s.usage = p->Type;
        trace("GdiType", p->Type);
        break;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
    trace("Width", s.width);
    trace("Height", s.height);
    trace("Format", s.format);
    s.pitch = (s.type == D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE)
                  ? g7_primary_stride(s.width)
                  : (s.width * 4u);
    if (!valid_surface(&s))
        return STATUS_NOT_SUPPORTED;
    RtlCopyMemory(q->pAllocationPrivateDriverData, &s, sizeof(s));
    return STATUS_SUCCESS;
}
static NTSTATUS G7CreateAllocation(IN_CONST_HANDLE ctx, INOUT_PDXGKARG_CREATEALLOCATION q) {
    trace("Allocate", q->NumAllocations);
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = ctx;
    if (!q->NumAllocations || q->NumAllocations > 128u)
        return STATUS_NOT_SUPPORTED;
    if (!q->pAllocationInfo)
        return STATUS_INVALID_PARAMETER;
    UINT created = 0;
    NTSTATUS status = STATUS_SUCCESS;
    for (UINT j = 0; j < q->NumAllocations; j++) {
        DXGK_ALLOCATIONINFO *i = q->pAllocationInfo + j;
        if (!i->pPrivateDriverData || i->PrivateDriverDataSize != sizeof(SURFACE)) {
            status = STATUS_INVALID_PARAMETER;
            goto fail;
        }
        SURFACE s;
        RtlCopyMemory(&s, i->pPrivateDriverData, sizeof(s));
        if (!valid_surface(&s)) {
            status = STATUS_INVALID_PARAMETER;
            goto fail;
        }
        G7_ALLOC *record = ExAllocatePoolWithTag(NonPagedPool, sizeof(*record), 'sW7G');
        if (!record) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        SIZE_T alloc_bytes = (s.type == G7_KMD_STDALLOC_3D_APERTURE)
                                 ? (SIZE_T)s.usage
                                 : ((SIZE_T)s.pitch * s.height);
        record->s = s;
        record->magic = G7_ALLOC_MAGIC;
        record->surf_id = g7_next_surf_id(a);
        record->byte_size = (UINT32)alloc_bytes;
        i->Alignment = PAGE_SIZE;
        i->Size = (alloc_bytes + 3u) & ~(SIZE_T)3u;
        i->PitchAlignedSize = i->Size;
        i->PreferredSegment.Value = 1;
        i->SupportedReadSegmentSet = 1;
        i->SupportedWriteSegmentSet = 1;
        i->EvictionSegmentSet = 0;
        i->Flags.CpuVisible = 1;
        i->Flags.SynchronousPaging = 1;
        if (s.type == D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE) {
            i->PreferredSegment.Value = 1;
            i->SupportedReadSegmentSet = 1;
            i->SupportedWriteSegmentSet = 1;
            i->EvictionSegmentSet = 0;
        } else if (s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE ||
                   s.type == D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE ||
                   s.type == D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE ||
                   s.type == G7_KMD_STDALLOC_3D_APERTURE) {
            i->PreferredSegment.Value = 2;
            i->SupportedReadSegmentSet = 2;
            i->SupportedWriteSegmentSet = 2;
            i->Flags.Cached = 1;
            if (s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE &&
                s.usage == D3DKMDT_GDISURFACE_EXISTINGSYSMEM)
                i->Flags.ExistingSysMem = 1;
        }
        i->hAllocation = record;
        created++;
    }
    return STATUS_SUCCESS;
fail:
    for (UINT k = 0; k < created; k++) {
        ExFreePoolWithTag(q->pAllocationInfo[k].hAllocation, 'sW7G');
        q->pAllocationInfo[k].hAllocation = NULL;
    }
    return status;
#else
    if (!q->NumAllocations || q->NumAllocations > 128u)
        return STATUS_NOT_SUPPORTED;
    if (!q->pAllocationInfo)
        return STATUS_INVALID_PARAMETER;
    UINT created = 0;
    NTSTATUS status = STATUS_SUCCESS;
    for (UINT j = 0; j < q->NumAllocations; j++) {
        DXGK_ALLOCATIONINFO *i = q->pAllocationInfo + j;
        if (!i->pPrivateDriverData || i->PrivateDriverDataSize != sizeof(SURFACE)) {
            status = STATUS_INVALID_PARAMETER;
            goto fail_base;
        }
        SURFACE s;
        RtlCopyMemory(&s, i->pPrivateDriverData, sizeof(s));
        if (!valid_surface(&s)) {
            status = STATUS_INVALID_PARAMETER;
            goto fail_base;
        }
        SURFACE *record = ExAllocatePoolWithTag(NonPagedPool, sizeof(s), 'sW7G');
        if (!record) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail_base;
        }
        *record = s;
        i->Alignment = PAGE_SIZE;
        i->Size = (SIZE_T)s.pitch * s.height;
        i->PitchAlignedSize = i->Size;
        i->PreferredSegment.Value = 1;
        i->SupportedReadSegmentSet = 1;
        i->SupportedWriteSegmentSet = 1;
        i->EvictionSegmentSet = 0;
        i->Flags.CpuVisible = 1;
        i->Flags.SynchronousPaging = 1;
        if (s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE ||
            s.type == D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE) {
            i->PreferredSegment.Value = 2;
            i->SupportedReadSegmentSet = 2;
            i->SupportedWriteSegmentSet = 2;
            i->Flags.Cached = 1;
            if (s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE &&
                s.usage == D3DKMDT_GDISURFACE_EXISTINGSYSMEM)
                i->Flags.ExistingSysMem = 1;
        }
        i->hAllocation = record;
        created++;
    }
    return STATUS_SUCCESS;
fail_base:
    for (UINT k = 0; k < created; k++) {
        ExFreePoolWithTag(q->pAllocationInfo[k].hAllocation, 'sW7G');
        q->pAllocationInfo[k].hAllocation = NULL;
    }
    return status;
#endif
}
static NTSTATUS G7DestroyAllocation(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_DESTROYALLOCATION q) {
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = ctx;
#endif
    trace("DestroyAllocation", q->NumAllocations);
    for (UINT j = 0; j < q->NumAllocations; j++) {
        if (q->pAllocationList[j]) {
#ifdef G7_LAB_TRIANGLE
            G7_ALLOC *rec = (G7_ALLOC *)q->pAllocationList[j];
            if (a->render3d && rec->magic == G7_ALLOC_MAGIC)
                g7_3d_unregister(a, rec->surf_id);
            if (a->accel2d && rec->magic == G7_ALLOC_MAGIC)
                g7_2d_unregister(a, rec->surf_id);
            rec->magic = 0u;
#endif
            ExFreePoolWithTag(q->pAllocationList[j], 'sW7G');
        }
    }
    return STATUS_SUCCESS;
}
static NTSTATUS G7DescribeAllocation(IN_CONST_HANDLE ctx, INOUT_PDXGKARG_DESCRIBEALLOCATION q) {
    SURFACE *s = q->hAllocation;
    trace("Describe", s->type);
    q->Width = s->width;
    q->Height = s->height;
    q->Format = s->format;
    q->RefreshRate = s->refresh;
    q->MultisampleMethod = (D3DDDI_MULTISAMPLINGMETHOD){1, 0};
    q->PrivateDriverFormatAttribute = 0;
    return STATUS_SUCCESS;
}
static NTSTATUS G7OpenAllocation(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_OPENALLOCATION q) {
    ADAPTER *a = ctx;
    trace("Open", q->NumAllocations);
    for (UINT j = 0; j < q->NumAllocations; j++) {
        DXGK_OPENALLOCATIONINFO *p = q->pOpenAllocation + j;
        DXGKARGCB_GETHANDLEDATA get = {.hObject = p->hAllocation, .Type = DXGK_HANDLE_ALLOCATION};
        p->hDeviceSpecificAllocation = a->k.DxgkCbGetHandleData(&get);
        if (!p->hDeviceSpecificAllocation)
            return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS G7CloseAllocation(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_CLOSEALLOCATION q) {
    trace("Close", q->NumAllocations);
    return STATUS_SUCCESS;
}

static PUCHAR segment(ADAPTER *a, PHYSICAL_ADDRESS address, SIZE_T bytes) {
    if (!a->fb || address.HighPart || address.LowPart >= a->bytes ||
        bytes > a->bytes - address.LowPart)
        return NULL;
    return a->fb + address.LowPart;
}
static PUCHAR pages(PMDL mdl, UINT start, SIZE_T length) {
    if (!mdl || start > MmGetMdlByteCount(mdl) / PAGE_SIZE)
        return NULL;
    SIZE_T skip = (SIZE_T)start * PAGE_SIZE;
    if (length > MmGetMdlByteCount(mdl) - skip)
        return NULL;
    PUCHAR p = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
    return p ? p + skip : NULL;
}
static NTSTATUS G7BuildPagingBuffer(IN_CONST_HANDLE ctx, IN_PDXGKARG_BUILDPAGINGBUFFER q) {
    ADAPTER *a = ctx;
    trace("Paging", q->Operation);
    if (q->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT) {
        SIZE_T start = q->MapApertureSegment.OffsetInPages,
               count = q->MapApertureSegment.NumberOfPages;
        if (q->MapApertureSegment.SegmentId != 2 || start >= APERTURE_PAGES ||
            count > APERTURE_PAGES - start)
            return STATUS_INVALID_PARAMETER;
        PUCHAR map =
            pages(q->MapApertureSegment.pMdl, q->MapApertureSegment.MdlOffset, count * PAGE_SIZE);
        if (!map)
            return STATUS_INSUFFICIENT_RESOURCES;
#ifdef G7_LAB_TRIANGLE
        PMDL mdl = q->MapApertureSegment.pMdl;
        SIZE_T mdl_pages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(mdl),
                                                          MmGetMdlByteCount(mdl));
        UINT mdl_off = q->MapApertureSegment.MdlOffset;
        if (mdl_off > mdl_pages || count > mdl_pages - mdl_off)
            return STATUS_INVALID_PARAMETER;
        PPFN_NUMBER pfn_arr = MmGetMdlPfnArray(mdl);
        for (SIZE_T i = 0; i < count; i++) {
            a->aperture[start + i] = map + i * PAGE_SIZE;
            if (a->aperture_pfn) {
                PFN_NUMBER pfn = pfn_arr[mdl_off + i];
                a->aperture_pfn[start + i] = (pfn <= 0xFFFFFFFFull) ? (UINT32)pfn : 0xFFFFFFFFu;
            }
        }
#else
        for (SIZE_T i = 0; i < count; i++)
            a->aperture[start + i] = map + i * PAGE_SIZE;
#endif
        return STATUS_SUCCESS;
    }
    if (q->Operation == DXGK_OPERATION_UNMAP_APERTURE_SEGMENT) {
        SIZE_T start = q->UnmapApertureSegment.OffsetInPages,
               count = q->UnmapApertureSegment.NumberOfPages;
        if (q->UnmapApertureSegment.SegmentId != 2 || start >= APERTURE_PAGES ||
            count > APERTURE_PAGES - start)
            return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
        if (a->render3d)
            g7_3d_unmap_aperture_range(a, (UINT32)start, (UINT32)count);
        if (a->accel2d)
            g7_2d_unmap_aperture_range(a, (UINT32)start, (UINT32)count);
        if (a->aperture_pfn)
            RtlZeroMemory(a->aperture_pfn + start, sizeof(UINT32) * count);
#endif
        RtlZeroMemory(a->aperture + start, sizeof(PUCHAR) * count);
        return STATUS_SUCCESS;
    }
    if (q->Operation == DXGK_OPERATION_DISCARD_CONTENT)
        return STATUS_SUCCESS;
    if (q->Operation == DXGK_OPERATION_FILL) {
        SIZE_T n = q->Fill.FillSize;
        if ((n % 4) || (q->Fill.Destination.SegmentAddress.LowPart % 4))
            return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
        if (q->Fill.Destination.SegmentId == 2) {
            if (q->Fill.Destination.SegmentAddress.HighPart ||
                !g7_aperture_mapped(a, q->Fill.Destination.SegmentAddress.LowPart, n))
                return STATUS_INVALID_PARAMETER;
            if (a->render3d)
                g7_3d_sync_range(a, 2u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, FALSE);
            if (a->accel2d)
                g7_2d_sync_range(a, 2u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, FALSE);
            g7_aperture_fill(a, q->Fill.Destination.SegmentAddress.LowPart, n, q->Fill.FillPattern);
            KeMemoryBarrier();
            if (a->render3d)
                g7_3d_sync_range(a, 2u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            if (a->accel2d)
                g7_2d_sync_range(a, 2u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            return STATUS_SUCCESS;
        }
#endif
        if (q->Fill.Destination.SegmentId != 1)
            return STATUS_INVALID_PARAMETER;
        ULONG *p = (ULONG *)segment(a, q->Fill.Destination.SegmentAddress, n);
        if (!p)
            return STATUS_INVALID_PARAMETER;
#ifdef G7_LAB_TRIANGLE
        if (a->render3d)
            g7_3d_sync_range(a, 1u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, FALSE);
        if (a->accel2d)
            g7_2d_sync_range(a, 1u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, FALSE);
#endif
        for (SIZE_T i = 0; i < n / 4; i++)
            p[i] = q->Fill.FillPattern;
        KeMemoryBarrier();
#ifdef G7_LAB_TRIANGLE
        if (a->render3d)
            g7_3d_sync_range(a, 1u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
        if (a->accel2d)
            g7_2d_sync_range(a, 1u, q->Fill.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
#endif
        return STATUS_SUCCESS;
    }
    if (q->Operation == DXGK_OPERATION_TRANSFER) {
        SIZE_T n = q->Transfer.TransferSize;
#ifdef G7_LAB_TRIANGLE
        UINT src_seg = q->Transfer.Source.SegmentId;
        UINT dst_seg = q->Transfer.Destination.SegmentId;
        if (src_seg > 2 || dst_seg > 2 || n > APERTURE_BYTES)
            return STATUS_INVALID_PARAMETER;
        if (a->render3d) {
            if (src_seg == 1 || src_seg == 2)
                g7_3d_sync_range(a, src_seg, q->Transfer.Source.SegmentAddress.LowPart, (UINT32)n, FALSE);
            if (dst_seg == 1 || dst_seg == 2)
                g7_3d_sync_range(a, dst_seg, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, FALSE);
        }
        if (a->accel2d) {
            if (src_seg == 1 || src_seg == 2)
                g7_2d_sync_range(a, src_seg, q->Transfer.Source.SegmentAddress.LowPart, (UINT32)n, FALSE);
            if (dst_seg == 1 || dst_seg == 2)
                g7_2d_sync_range(a, dst_seg, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, FALSE);
        }
        if (src_seg == 2 && dst_seg == 2) {
            if (q->Transfer.Source.SegmentAddress.HighPart ||
                q->Transfer.Destination.SegmentAddress.HighPart ||
                !g7_aperture_mapped(a, q->Transfer.Source.SegmentAddress.LowPart, n) ||
                !g7_aperture_mapped(a, q->Transfer.Destination.SegmentAddress.LowPart, n))
                return STATUS_INVALID_PARAMETER;
            g7_aperture_copy_within(a, q->Transfer.Destination.SegmentAddress.LowPart,
                                    q->Transfer.Source.SegmentAddress.LowPart, n);
            KeMemoryBarrier();
            if (a->render3d)
                g7_3d_sync_range(a, 2u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            if (a->accel2d)
                g7_2d_sync_range(a, 2u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            return STATUS_SUCCESS;
        }
        if (src_seg == 2) {
            if (q->Transfer.Source.SegmentAddress.HighPart ||
                !g7_aperture_mapped(a, q->Transfer.Source.SegmentAddress.LowPart, n))
                return STATUS_INVALID_PARAMETER;
            PUCHAR dst = dst_seg ? segment(a, q->Transfer.Destination.SegmentAddress, n)
                                 : pages(q->Transfer.Destination.pMdl, q->Transfer.MdlOffset, n);
            if (!dst)
                return STATUS_INVALID_PARAMETER;
            g7_aperture_copy_out(a, q->Transfer.Source.SegmentAddress.LowPart, dst, n);
            KeMemoryBarrier();
            if (a->render3d && dst_seg == 1)
                g7_3d_sync_range(a, 1u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            if (a->accel2d && dst_seg == 1)
                g7_2d_sync_range(a, 1u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            return STATUS_SUCCESS;
        }
        if (dst_seg == 2) {
            if (q->Transfer.Destination.SegmentAddress.HighPart ||
                !g7_aperture_mapped(a, q->Transfer.Destination.SegmentAddress.LowPart, n))
                return STATUS_INVALID_PARAMETER;
            PUCHAR src = src_seg ? segment(a, q->Transfer.Source.SegmentAddress, n)
                                 : pages(q->Transfer.Source.pMdl, q->Transfer.MdlOffset, n);
            if (!src)
                return STATUS_INVALID_PARAMETER;
            g7_aperture_copy_in(a, q->Transfer.Destination.SegmentAddress.LowPart, src, n);
            KeMemoryBarrier();
            if (a->render3d)
                g7_3d_sync_range(a, 2u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            if (a->accel2d)
                g7_2d_sync_range(a, 2u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
            return STATUS_SUCCESS;
        }
#endif
        if (q->Transfer.Source.SegmentId > 1 || q->Transfer.Destination.SegmentId > 1 ||
            n > a->bytes)
            return STATUS_INVALID_PARAMETER;
        PUCHAR src = q->Transfer.Source.SegmentId
                         ? segment(a, q->Transfer.Source.SegmentAddress, n)
                         : pages(q->Transfer.Source.pMdl, q->Transfer.MdlOffset, n);
        PUCHAR dst = q->Transfer.Destination.SegmentId
                         ? segment(a, q->Transfer.Destination.SegmentAddress, n)
                         : pages(q->Transfer.Destination.pMdl, q->Transfer.MdlOffset, n);
        if (!src || !dst)
            return STATUS_INVALID_PARAMETER;
        RtlMoveMemory(dst, src, n);
        KeMemoryBarrier();
#ifdef G7_LAB_TRIANGLE
        if (a->render3d && q->Transfer.Destination.SegmentId == 1)
            g7_3d_sync_range(a, 1u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
        if (a->accel2d && q->Transfer.Destination.SegmentId == 1)
            g7_2d_sync_range(a, 1u, q->Transfer.Destination.SegmentAddress.LowPart, (UINT32)n, TRUE);
#endif
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}
