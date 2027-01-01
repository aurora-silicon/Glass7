/* VidPN negotiation. Only identity transformation on one fixed output. */
static NTSTATUS G7QueryVidPnHWCapability(IN_CONST_HANDLE a,
                                         INOUT_PDXGKARG_QUERYVIDPNHWCAPABILITY q) {
    trace("QueryVidPnHW", q->TargetId);
    RtlZeroMemory(&q->VidPnHWCaps, sizeof(q->VidPnHWCaps));
    return STATUS_SUCCESS;
}
static NTSTATUS G7IsSupportedVidPn(IN_CONST_HANDLE device, INOUT_PDXGKARG_ISSUPPORTEDVIDPN q) {
    ADAPTER *a = device;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const D3DKMDT_VIDPN_PRESENT_PATH *path;
    SIZE_T n = 0;
    trace("Supported", !!q->hDesiredVidPn);
    q->IsVidPnSupported = TRUE;
    if (!q->hDesiredVidPn)
        return STATUS_SUCCESS;
    NTSTATUS s =
        a->k.DxgkCbQueryVidPnInterface(q->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = v->pfnGetTopology(q->hDesiredVidPn, &top, &ti);
    if (!NT_SUCCESS(s))
        return s;
    s = ti->pfnGetNumPaths(top, &n);
    if (!NT_SUCCESS(s) || n == 0)
        return s;
    q->IsVidPnSupported = FALSE;
    if (n != 1)
        return STATUS_SUCCESS;
    s = ti->pfnAcquireFirstPathInfo(top, &path);
    if (!NT_SUCCESS(s))
        return s;
    q->IsVidPnSupported = path->VidPnSourceId == 0 && path->VidPnTargetId == 0;
    ti->pfnReleasePathInfo(top, path);
    return STATUS_SUCCESS;
}

// Both profiles use one fixed virtual timing. The panel profile scales
// exactly 2x to the J516c framebuffer. Neither timing programs a physical CRTC.
#ifdef G7_PANEL
#define WIDTH 1728u
#define HEIGHT 1117u
#define TOTAL_WIDTH 1888u
#define TOTAL_HEIGHT 1150u
#define PIXEL_RATE (TOTAL_WIDTH * TOTAL_HEIGHT * 60u)
#define STANDARD D3DKMDT_VSS_OTHER
#else
#define WIDTH 800u
#define HEIGHT 600u
#define TOTAL_WIDTH 1056u
#define TOTAL_HEIGHT 628u
#define PIXEL_RATE 40000000u
#define STANDARD D3DKMDT_VSS_VESA_DMT
#endif
static void timing(D3DKMDT_VIDEO_SIGNAL_INFO *signal) {
    signal->VideoStandard = STANDARD;
    signal->TotalSize = (D3DKMDT_2DREGION){TOTAL_WIDTH, TOTAL_HEIGHT};
    signal->ActiveSize = (D3DKMDT_2DREGION){WIDTH, HEIGHT};
    signal->VSyncFreq = (D3DDDI_RATIONAL){PIXEL_RATE, TOTAL_WIDTH * TOTAL_HEIGHT};
    signal->HSyncFreq = (D3DDDI_RATIONAL){PIXEL_RATE, TOTAL_WIDTH};
    signal->PixelRate = PIXEL_RATE;
    signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}
static NTSTATUS G7RecommendMonitorModes(IN_CONST_HANDLE ctx,
                                        IN_CONST_PDXGKARG_RECOMMENDMONITORMODES_CONST q) {
    const DXGK_MONITORSOURCEMODESET_INTERFACE *i = q->pMonitorSourceModeSetInterface;
    D3DKMDT_HMONITORSOURCEMODESET set = q->hMonitorSourceModeSet;
    D3DKMDT_MONITOR_SOURCE_MODE *m;
    trace("Monitor", q->VideoPresentTargetId);
    NTSTATUS s = i->pfnCreateNewModeInfo(set, &m);
    if (!NT_SUCCESS(s))
        return s;
    timing(&m->VideoSignalInfo);
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges = (D3DKMDT_COLOR_COEFF_DYNAMIC_RANGES){8, 8, 8, 0};
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    s = i->pfnAddMode(set, m);
    if (!NT_SUCCESS(s))
        i->pfnReleaseModeInfo(set, m);
    trace("MonitorMode", s);
    return s == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET ? STATUS_SUCCESS : s;
}
static NTSTATUS source_modes(const DXGK_VIDPN_INTERFACE *v, D3DKMDT_HVIDPN pn) {
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *i;
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    D3DKMDT_VIDPN_SOURCE_MODE *m;
    NTSTATUS s = v->pfnAcquireSourceModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(s) && pinned)
        i->pfnReleaseModeInfo(set, pinned);
    v->pfnReleaseSourceModeSet(pn, set);
    if (!NT_SUCCESS(s) || pinned)
        return s;
    s = v->pfnCreateNewSourceModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnCreateNewModeInfo(set, &m);
    if (NT_SUCCESS(s)) {
        m->Type = D3DKMDT_RMT_GRAPHICS;
        m->Format.Graphics.PrimSurfSize = (D3DKMDT_2DREGION){WIDTH, HEIGHT};
        m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
        m->Format.Graphics.Stride = WIDTH * 4;
        m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        m->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
        m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        s = i->pfnAddMode(set, m);
        if (!NT_SUCCESS(s))
            i->pfnReleaseModeInfo(set, m);
        else
            s = v->pfnAssignSourceModeSet(pn, 0, set);
    }
    if (!NT_SUCCESS(s))
        v->pfnReleaseSourceModeSet(pn, set);
    return s;
}
static NTSTATUS target_modes(const DXGK_VIDPN_INTERFACE *v, D3DKMDT_HVIDPN pn) {
    const DXGK_VIDPNTARGETMODESET_INTERFACE *i;
    D3DKMDT_HVIDPNTARGETMODESET set;
    const D3DKMDT_VIDPN_TARGET_MODE *pinned = NULL;
    D3DKMDT_VIDPN_TARGET_MODE *m;
    NTSTATUS s = v->pfnAcquireTargetModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(s) && pinned)
        i->pfnReleaseModeInfo(set, pinned);
    v->pfnReleaseTargetModeSet(pn, set);
    if (!NT_SUCCESS(s) || pinned)
        return s;
    s = v->pfnCreateNewTargetModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnCreateNewModeInfo(set, &m);
    if (NT_SUCCESS(s)) {
        timing(&m->VideoSignalInfo);
        m->Preference = D3DKMDT_MP_PREFERRED;
        s = i->pfnAddMode(set, m);
        if (!NT_SUCCESS(s))
            i->pfnReleaseModeInfo(set, m);
        else
            s = v->pfnAssignTargetModeSet(pn, 0, set);
    }
    if (!NT_SUCCESS(s))
        v->pfnReleaseTargetModeSet(pn, set);
    return s;
}
static NTSTATUS G7EnumVidPnCofuncModality(IN_CONST_HANDLE ctx,
                                          IN_CONST_PDXGKARG_ENUMVIDPNCOFUNCMODALITY_CONST q) {
    ADAPTER *a = ctx;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const D3DKMDT_VIDPN_PRESENT_PATH *path;
    D3DKMDT_HVIDPN pn = q->hConstrainingVidPn;
    trace("EnumVidPn", q->EnumPivotType);
    NTSTATUS s = a->k.DxgkCbQueryVidPnInterface(pn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = v->pfnGetTopology(pn, &top, &ti);
    if (!NT_SUCCESS(s))
        return s;
    s = ti->pfnAcquireFirstPathInfo(top, &path);
    if (s == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(s))
        return s;
    D3DKMDT_VIDPN_PRESENT_PATH copy = *path;
    ti->pfnReleasePathInfo(top, path);
    if (copy.VidPnSourceId != 0 || copy.VidPnTargetId != 0)
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    if (q->EnumPivotType != D3DKMDT_EPT_VIDPNSOURCE) {
        s = source_modes(v, pn);
        trace("SourceModes", s);
        if (!NT_SUCCESS(s))
            return s;
    }
    if (q->EnumPivotType != D3DKMDT_EPT_VIDPNTARGET) {
        s = target_modes(v, pn);
        trace("TargetModes", s);
        if (!NT_SUCCESS(s))
            return s;
    }
    BOOLEAN change = FALSE;
    if (q->EnumPivotType != D3DKMDT_EPT_SCALING &&
        copy.ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
        copy.ContentTransformation.ScalingSupport =
            (D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT){.Identity = 1};
        change = TRUE;
    }
    if (q->EnumPivotType != D3DKMDT_EPT_ROTATION &&
        copy.ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
        copy.ContentTransformation.RotationSupport =
            (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT){.Identity = 1};
        change = TRUE;
    }
    if (change)
        s = ti->pfnUpdatePathSupportInfo(top, &copy);
    trace("SupportInfo", s);
    return s;
}

static void dispi(ADAPTER *a, UINT index, USHORT value) {
    WRITE_REGISTER_USHORT(a->regs + 0x280 + index, value);
}
static void scanout(ADAPTER *a) {
    UINT pixels = a->offset / 4u;
    USHORT y = (USHORT)(pixels / WIDTH);
    USHORT x = (USHORT)(pixels % WIDTH);
    // Clear X_OFFSET before updating Y_OFFSET so no intermediate (x, y) pair
    // can exceed VRAM bounds, while keeping offset 0 identical to (0, 0).
    dispi(a, 8, 0);
    dispi(a, 9, y);
    if (x)
        dispi(a, 8, x);
}
#ifdef G7_LAB_TRIANGLE
static BOOLEAN g7_aperture_mapped(const ADAPTER *a, UINT64 off, SIZE_T bytes) {
    if (off < APERTURE_BASE || off > (UINT64)APERTURE_BASE + APERTURE_BYTES)
        return FALSE;
    UINT64 rel = off - APERTURE_BASE;
    if (bytes > APERTURE_BYTES - rel)
        return FALSE;
    if (!bytes)
        return TRUE;
    UINT first = (UINT)(rel >> PAGE_SHIFT);
    UINT last = (UINT)((rel + bytes - 1u) >> PAGE_SHIFT);
    for (UINT p = first; p <= last; p++)
        if (!a->aperture[p])
            return FALSE;
    return TRUE;
}
static void g7_aperture_copy_out(const ADAPTER *a, UINT64 off, PUCHAR dst, SIZE_T bytes) {
    UINT64 rel = off - APERTURE_BASE;
    SIZE_T done = 0;
    while (done < bytes) {
        UINT64 cur = rel + done;
        UINT page = (UINT)(cur >> PAGE_SHIFT);
        SIZE_T page_off = (SIZE_T)(cur & (PAGE_SIZE - 1u));
        SIZE_T chunk = PAGE_SIZE - page_off;
        if (chunk > bytes - done)
            chunk = bytes - done;
        RtlCopyMemory(dst + done, a->aperture[page] + page_off, chunk);
        done += chunk;
    }
}
static void g7_aperture_copy_in(ADAPTER *a, UINT64 off, const UCHAR *src, SIZE_T bytes) {
    UINT64 rel = off - APERTURE_BASE;
    SIZE_T done = 0;
    while (done < bytes) {
        UINT64 cur = rel + done;
        UINT page = (UINT)(cur >> PAGE_SHIFT);
        SIZE_T page_off = (SIZE_T)(cur & (PAGE_SIZE - 1u));
        SIZE_T chunk = PAGE_SIZE - page_off;
        if (chunk > bytes - done)
            chunk = bytes - done;
        RtlCopyMemory(a->aperture[page] + page_off, src + done, chunk);
        done += chunk;
    }
}
static void g7_aperture_copy_within(ADAPTER *a, UINT64 dst_off, UINT64 src_off, SIZE_T bytes) {
    if (!bytes || dst_off == src_off)
        return;
    UINT64 dst_rel = dst_off - APERTURE_BASE;
    UINT64 src_rel = src_off - APERTURE_BASE;
    if (dst_rel < src_rel || dst_rel >= src_rel + bytes) {
        SIZE_T done = 0;
        while (done < bytes) {
            UINT64 s_cur = src_rel + done;
            UINT64 d_cur = dst_rel + done;
            SIZE_T s_off = (SIZE_T)(s_cur & (PAGE_SIZE - 1u));
            SIZE_T d_off = (SIZE_T)(d_cur & (PAGE_SIZE - 1u));
            SIZE_T chunk = bytes - done;
            if (chunk > PAGE_SIZE - s_off)
                chunk = PAGE_SIZE - s_off;
            if (chunk > PAGE_SIZE - d_off)
                chunk = PAGE_SIZE - d_off;
            RtlMoveMemory(a->aperture[(UINT)(d_cur >> PAGE_SHIFT)] + d_off,
                          a->aperture[(UINT)(s_cur >> PAGE_SHIFT)] + s_off, chunk);
            done += chunk;
        }
    } else {
        SIZE_T rem = bytes;
        while (rem) {
            UINT64 s_end = src_rel + rem;
            UINT64 d_end = dst_rel + rem;
            SIZE_T s_in = (SIZE_T)(s_end & (PAGE_SIZE - 1u));
            SIZE_T d_in = (SIZE_T)(d_end & (PAGE_SIZE - 1u));
            if (!s_in)
                s_in = PAGE_SIZE;
            if (!d_in)
                d_in = PAGE_SIZE;
            SIZE_T chunk = rem;
            if (chunk > s_in)
                chunk = s_in;
            if (chunk > d_in)
                chunk = d_in;
            rem -= chunk;
            UINT64 s_cur = src_rel + rem;
            UINT64 d_cur = dst_rel + rem;
            RtlMoveMemory(
                a->aperture[(UINT)(d_cur >> PAGE_SHIFT)] + (SIZE_T)(d_cur & (PAGE_SIZE - 1u)),
                a->aperture[(UINT)(s_cur >> PAGE_SHIFT)] + (SIZE_T)(s_cur & (PAGE_SIZE - 1u)),
                chunk);
        }
    }
}
static void g7_aperture_fill(ADAPTER *a, UINT64 off, SIZE_T bytes, ULONG pattern) {
    UINT64 rel = off - APERTURE_BASE;
    SIZE_T done = 0;
    while (done < bytes) {
        UINT64 cur = rel + done;
        UINT page = (UINT)(cur >> PAGE_SHIFT);
        SIZE_T page_off = (SIZE_T)(cur & (PAGE_SIZE - 1u));
        SIZE_T chunk = PAGE_SIZE - page_off;
        if (chunk > bytes - done)
            chunk = bytes - done;
        ULONG *p = (ULONG *)(a->aperture[page] + page_off);
        for (SIZE_T i = 0; i < chunk / 4u; i++)
            p[i] = pattern;
        done += chunk;
    }
}
static NTSTATUS g7_scanout_aperture(ADAPTER *a, UINT seg2_off) {
    SIZE_T row_bytes = (SIZE_T)WIDTH * 4u;
    SIZE_T frame_bytes = row_bytes * (SIZE_T)HEIGHT;
    if (!a->fb || frame_bytes > a->bytes)
        return STATUS_INVALID_PARAMETER;
    if (!g7_aperture_mapped(a, (UINT64)seg2_off, frame_bytes))
        return STATUS_INVALID_PARAMETER;
    for (UINT y = 0; y < HEIGHT; y++) {
        SIZE_T row_off = (SIZE_T)y * row_bytes;
        g7_aperture_copy_out(a, (UINT64)seg2_off + row_off, a->fb + row_off, row_bytes);
    }
    KeMemoryBarrier();
    a->offset = 0;
    if (a->mode && a->regs)
        scanout(a);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}
#endif
static NTSTATUS G7CommitVidPn(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_COMMITVIDPN_CONST q) {
    ADAPTER *a = ctx;
    trace("Commit", q->AffectedVidPnSourceId);
    if (!a->regs)
        return STATUS_DEVICE_NOT_READY;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *i;
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    D3DKMDT_HVIDPN pn = q->hFunctionalVidPn;
    NTSTATUS s = a->k.DxgkCbQueryVidPnInterface(pn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = v->pfnAcquireSourceModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(s) && pinned) {
        const D3DKMDT_GRAPHICS_RENDERING_FORMAT *f = &pinned->Format.Graphics;
        if (pinned->Type != D3DKMDT_RMT_GRAPHICS || f->PrimSurfSize.cx != WIDTH ||
            f->PrimSurfSize.cy != HEIGHT || f->PixelFormat != D3DDDIFMT_A8R8G8B8 ||
            f->Stride != WIDTH * 4)
            s = STATUS_INVALID_PARAMETER;
        i->pfnReleaseModeInfo(set, pinned);
    }
    v->pfnReleaseSourceModeSet(pn, set);
    trace("CommitPinned", s);
    if (!NT_SUCCESS(s))
        return s;
    a->mode = pinned != NULL && !q->Flags.PathPoweredOff;
    if (a->mode) {
        dispi(a, 4, 0);
        dispi(a, 1, WIDTH);
        dispi(a, 2, HEIGHT);
        dispi(a, 3, 32);
        dispi(a, 4, 0xc1);
        dispi(a, 6, WIDTH);
        scanout(a);
    }
    return STATUS_SUCCESS;
}
static NTSTATUS G7SetVidPnSourceAddress(IN_CONST_HANDLE ctx,
                                        IN_CONST_PDXGKARG_SETVIDPNSOURCEADDRESS q) {
    ADAPTER *a = ctx;
    trace("Address", q->PrimaryAddress.LowPart);
    trace("Segment", q->PrimarySegment);
    if (q->VidPnSourceId != 0)
        return STATUS_INVALID_PARAMETER;
    if (!q->hAllocation)
        return STATUS_SUCCESS;
#ifdef G7_LAB_TRIANGLE
    if (a->accel2d) {
        const UINT32 *hdr_p = (const UINT32 *)q->hAllocation;
        /* G7_ALLOC starts with 32-byte SURFACE followed by magic + surf_id. */
        if (hdr_p[8] == 0x41323747u)
            (void)g7_2d_sync_read(a, hdr_p[9]);
    }
    if (q->PrimarySegment == 2) {
        if (q->PrimaryAddress.HighPart)
            return STATUS_INVALID_PARAMETER;
        NTSTATUS s = g7_scanout_aperture(a, q->PrimaryAddress.LowPart);
        if (!NT_SUCCESS(s))
            return s;
        a->vsync_addr = q->PrimaryAddress.LowPart;
        return STATUS_SUCCESS;
    }
#endif
    if (q->PrimarySegment != 1 || q->PrimaryAddress.HighPart ||
        (q->PrimaryAddress.LowPart & 3u) || WIDTH * HEIGHT * 4u > a->bytes ||
        q->PrimaryAddress.LowPart > a->bytes - WIDTH * HEIGHT * 4u)
        return STATUS_INVALID_PARAMETER;
    a->offset = q->PrimaryAddress.LowPart;
    if (a->mode && a->regs)
        scanout(a);
#ifdef G7_LAB_TRIANGLE
    a->vsync_addr = q->PrimaryAddress.LowPart;
#endif
    return STATUS_SUCCESS;
}
static NTSTATUS G7SetVidPnSourceVisibility(IN_CONST_HANDLE ctx,
                                           IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY q) {
    ADAPTER *a = ctx;
    trace("Visible", q->Visible);
    if (q->VidPnSourceId != 0 && q->VidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_INVALID_PARAMETER;
    a->visible = q->Visible;
    return STATUS_SUCCESS;
}
static NTSTATUS
G7UpdateActiveVidPnPresentPath(IN_CONST_HANDLE ctx,
                               IN_CONST_PDXGKARG_UPDATEACTIVEVIDPNPRESENTPATH_CONST q) {
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = ctx;
    if (!a || !q)
        return STATUS_INVALID_PARAMETER;
    trace("UpdatePath", q->VidPnPresentPathInfo.VidPnTargetId);
    if (q->VidPnPresentPathInfo.VidPnTargetId != 0)
        return STATUS_INVALID_PARAMETER;
    const D3DKMDT_GAMMA_RAMP *gr = &q->VidPnPresentPathInfo.GammaRamp;
    switch (gr->Type) {
    case D3DDDI_GAMMARAMP_UNINITIALIZED:
        return STATUS_SUCCESS;
    case D3DDDI_GAMMARAMP_DEFAULT:
        a->has_gamma = FALSE;
        RtlZeroMemory(&a->gamma, sizeof(a->gamma));
        return STATUS_SUCCESS;
    case D3DDDI_GAMMARAMP_RGB256x3x16:
        if (gr->DataSize != sizeof(D3DDDI_GAMMA_RAMP_RGB256x3x16) || !gr->Data.pRgb256x3x16)
            return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(&a->gamma, gr->Data.pRgb256x3x16, sizeof(a->gamma));
        a->has_gamma = TRUE;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
#else
    trace("UpdatePath", q->VidPnPresentPathInfo.VidPnTargetId);
    return q->VidPnPresentPathInfo.VidPnTargetId == 0 ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
#endif
}
