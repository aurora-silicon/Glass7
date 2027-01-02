/* Resource allocation, CPU mapping, Clear, ColorFill, Blt, TexBlt, BufBlt, and Present. */

#ifdef G7_LAB_PS20
static HRESULT umd_accel2d_escape(G7_DEVICE *dev, UINT32 op, D3DKMT_HANDLE hAlloc) {
    if (!dev || !dev->cb.pfnEscapeCb || !dev->adapter)
        return E_NOTIMPL;
    G7_2D_SYNC_ESCAPE esc;
    umd_zero(&esc, sizeof(esc));
    esc.magic = G7_2D_SYNC_MAGIC;
    esc.op = op;
    esc.hAllocation = hAlloc;

    D3DDDICB_ESCAPE e;
    umd_zero(&e, sizeof(e));
    e.hDevice = dev->hRTDevice;
    e.hContext = dev->hContext;
    e.Flags.HardwareAccess = 1u;
    e.pPrivateDriverData = &esc;
    e.PrivateDriverDataSize = sizeof(esc);

    HRESULT hr = dev->cb.pfnEscapeCb(dev->adapter->hRTAdapter, &e);
    if (SUCCEEDED(hr))
        dev->accel2d_caps = esc.caps_out;
    return hr;
}

static void umd_accel2d_query_caps(G7_DEVICE *dev) {
    if (!dev)
        return;
    dev->accel2d_caps = 0u;
    if (FAILED(umd_accel2d_escape(dev, G7_2D_ESC_QUERY_CAPS, 0u)))
        dev->accel2d_caps = 0u;
}

static void umd_accel2d_sync_read(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc) {
    if (!dev || !dev->accel2d_caps || !hAlloc)
        return;
    (void)umd_accel2d_escape(dev, G7_2D_ESC_SYNC_READ, hAlloc);
}

static void umd_accel2d_mark_cpu_dirty(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc) {
    if (!dev || !dev->accel2d_caps || !hAlloc)
        return;
    (void)umd_accel2d_escape(dev, G7_2D_ESC_MARK_CPU_DIRTY, hAlloc);
}

static HRESULT umd_flush_accel2d_batch(G7_DEVICE *dev) {
    if (!dev)
        return E_INVALIDARG;
    UINT32 op_count = dev->accel2d_batch.op_count;
    if (op_count == 0u)
        return S_OK;

    UINT32 op_bytes = dev->accel2d_batch.op_bytes;
    UINT32 alloc_count = dev->accel2d_batch.alloc_count;
    dev->accel2d_batch.op_count = 0u;
    dev->accel2d_batch.op_bytes = 0u;
    dev->accel2d_batch.alloc_count = 0u;

    if (!dev->hContext || !dev->cb.pfnRenderCb ||
        !dev->cmd_buf || !dev->alloc_list || alloc_count == 0u ||
        sizeof(G7_RENDER_2D_HDR) + op_bytes > dev->cmd_buf_size ||
        alloc_count > dev->alloc_list_size) {
        dev->accel2d_caps = 0u;
        return D3DDDIERR_INVALIDCALL;
    }

    G7_RENDER_2D_HDR hdr;
    hdr.magic = G7_RENDER_2D_MAGIC;
    hdr.op_count = op_count;
    hdr.op_bytes = op_bytes;
    hdr.flags = 0u;
    umd_copy(dev->cmd_buf, &hdr, sizeof(hdr));

    D3DDDICB_RENDER rcb;
    umd_zero(&rcb, sizeof(rcb));
    rcb.CommandLength = (UINT)(sizeof(G7_RENDER_2D_HDR) + op_bytes);
    rcb.CommandOffset = 0u;
    rcb.NumAllocations = alloc_count;
    rcb.NumPatchLocations = 0u;
    rcb.hContext = dev->hContext;

    HRESULT hr = dev->cb.pfnRenderCb(dev->hRTDevice, &rcb);
    if (FAILED(hr)) {
        dev->accel2d_caps = 0u;
        return hr;
    }

    dev->cmd_buf = rcb.pNewCommandBuffer;
    dev->cmd_buf_size = rcb.NewCommandBufferSize;
    dev->alloc_list = rcb.pNewAllocationList;
    dev->alloc_list_size = rcb.NewAllocationListSize;
    dev->patch_list = rcb.pNewPatchLocationList;
    dev->patch_list_size = rcb.NewPatchLocationListSize;
    return S_OK;
}

static HRESULT umd_flush_pending_blts(G7_DEVICE *dev);

static HRESULT umd_flush_gpu(G7_DEVICE *dev) {
    if (!dev)
        return E_INVALIDARG;
    HRESULT hr = S_OK;
    if (dev->r3d.op_count > 0u) {
        hr = umd_r3d_flush_batch(dev);
        if (FAILED(hr))
            return hr;
    }
    if (dev->accel2d_batch.op_count > 0u) {
        hr = umd_flush_accel2d_batch(dev);
        if (FAILED(hr))
            return hr;
    }
    if (dev->pending_blts.rect_count > 0u)
        hr = umd_flush_pending_blts(dev);
    return hr;
}

static void umd_r3d_invalidate_dst_alloc(G7_DEVICE *dev, D3DKMT_HANDLE dst_alloc) {
    if (!dev || !dev->r3d.caps || !dst_alloc)
        return;
    if (dev->r3d.bound_rt_alloc == dst_alloc)
        dev->r3d.bound_rt_alloc = 0u;
    for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
        for (UINT k = 0u; k < r->surf_count; ++k) {
            if (r->subs[k].has_km_alloc && r->subs[k].hAllocation == dst_alloc) {
                r->subs[k].r3d_cpu_dirty = TRUE;
                r->subs[k].r3d_gpu_dirty = FALSE;
                r->r3d_cpu_ver++;
            }
        }
    }
}

static HRESULT umd_accel2d_emit_op(G7_DEVICE *dev,
                                   D3DKMT_HANDLE src_alloc,
                                   D3DKMT_HANDLE dst_alloc,
                                   const VOID *op_data,
                                   UINT32 op_size) {
    if (!dev || !dst_alloc || !op_data || op_size < sizeof(G7_RENDER_OP_HDR) ||
        (op_size & 15u) != 0u || op_size > G7_RENDER_2D_MAX_OP_BYTES)
        return E_INVALIDARG;

    if (dev->r3d.op_count > 0u) {
        HRESULT hr3 = umd_r3d_flush_batch(dev);
        if (FAILED(hr3))
            return hr3;
    }
    if (dev->pending_blts.rect_count > 0u) {
        HRESULT hr = umd_flush_pending_blts(dev);
        if (FAILED(hr))
            return hr;
    }

    UINT32 max_cmd = dev->cmd_buf_size;
    UINT32 priv_cap = (UINT32)sizeof(G7_RENDER_2D_HDR) + G7_RENDER_2D_MAX_OP_BYTES;
    if (max_cmd > priv_cap)
        max_cmd = priv_cap;
    UINT32 max_allocs = dev->alloc_list_size;
    if (max_allocs > G7_2D_MAX_SURFACES)
        max_allocs = G7_2D_MAX_SURFACES;

    if (!dev->cmd_buf || !dev->alloc_list ||
        max_cmd < (UINT32)sizeof(G7_RENDER_2D_HDR) + op_size || max_allocs < 2u) {
        dev->accel2d_caps = 0u;
        return D3DDDIERR_INVALIDCALL;
    }

    UINT32 cur_allocs = dev->accel2d_batch.alloc_count;
    UINT32 src_idx = G7_RENDER_2D_NO_ALLOC;
    UINT32 dst_idx = G7_RENDER_2D_NO_ALLOC;
    for (UINT32 i = 0u; i < cur_allocs; ++i) {
        if (dev->alloc_list[i].hAllocation == dst_alloc)
            dst_idx = i;
        if (src_alloc != 0u && dev->alloc_list[i].hAllocation == src_alloc)
            src_idx = i;
    }
    UINT32 need_allocs = (dst_idx == G7_RENDER_2D_NO_ALLOC ? 1u : 0u) +
                         ((src_alloc != 0u && src_alloc != dst_alloc &&
                           src_idx == G7_RENDER_2D_NO_ALLOC) ? 1u : 0u);

    if (dev->accel2d_batch.op_count >= G7_RENDER_2D_MAX_OPS ||
        (UINT32)sizeof(G7_RENDER_2D_HDR) + dev->accel2d_batch.op_bytes + op_size > max_cmd ||
        cur_allocs + need_allocs > max_allocs) {
        HRESULT hr = umd_flush_accel2d_batch(dev);
        if (FAILED(hr))
            return hr;
        max_cmd = dev->cmd_buf_size;
        if (max_cmd > priv_cap)
            max_cmd = priv_cap;
        max_allocs = dev->alloc_list_size;
        if (max_allocs > G7_2D_MAX_SURFACES)
            max_allocs = G7_2D_MAX_SURFACES;
        if (!dev->cmd_buf || !dev->alloc_list ||
            max_cmd < (UINT32)sizeof(G7_RENDER_2D_HDR) + op_size || max_allocs < 2u) {
            dev->accel2d_caps = 0u;
            return D3DDDIERR_INVALIDCALL;
        }
        cur_allocs = 0u;
        src_idx = G7_RENDER_2D_NO_ALLOC;
        dst_idx = G7_RENDER_2D_NO_ALLOC;
    }

    if (dst_idx == G7_RENDER_2D_NO_ALLOC) {
        dst_idx = cur_allocs++;
        umd_zero(&dev->alloc_list[dst_idx], sizeof(D3DDDI_ALLOCATIONLIST));
        dev->alloc_list[dst_idx].hAllocation = dst_alloc;
        dev->alloc_list[dst_idx].WriteOperation = 1u;
    } else {
        dev->alloc_list[dst_idx].WriteOperation = 1u;
    }

    if (src_alloc != 0u) {
        if (src_alloc == dst_alloc) {
            src_idx = dst_idx;
        } else if (src_idx == G7_RENDER_2D_NO_ALLOC) {
            src_idx = cur_allocs++;
            umd_zero(&dev->alloc_list[src_idx], sizeof(D3DDDI_ALLOCATIONLIST));
            dev->alloc_list[src_idx].hAllocation = src_alloc;
            dev->alloc_list[src_idx].WriteOperation = 0u;
        }
    }
    dev->accel2d_batch.alloc_count = cur_allocs;

    UINT8 *slot = (UINT8 *)dev->cmd_buf + sizeof(G7_RENDER_2D_HDR) + dev->accel2d_batch.op_bytes;
    umd_copy(slot, op_data, op_size);
    G7_RENDER_OP_HDR *oh = (G7_RENDER_OP_HDR *)slot;
    oh->src_alloc_idx = src_idx;
    oh->dst_alloc_idx = dst_idx;

    dev->accel2d_batch.op_count++;
    dev->accel2d_batch.op_bytes += op_size;
    umd_r3d_invalidate_dst_alloc(dev, dst_alloc);
    /* Prefer an owned, lockable allocation for subsequent D3DQUERYTYPE_EVENT
     * VidSch fence waits; opened_shared targets cannot be locked in a non-owner. */
    {
        BOOLEAN dst_lockable = FALSE;
        BOOLEAN src_lockable = FALSE;
        for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
            if (r->opened_shared)
                continue;
            for (UINT k = 0u; k < r->surf_count; ++k) {
                if (!r->subs[k].has_km_alloc || r->subs[k].app_locked)
                    continue;
                if (r->subs[k].hAllocation == dst_alloc)
                    dst_lockable = TRUE;
                if (src_alloc != 0u && r->subs[k].hAllocation == src_alloc)
                    src_lockable = TRUE;
            }
            if (dst_lockable)
                break;
        }
        if (dst_lockable)
            dev->accel2d_last_dst = dst_alloc;
        else if (src_lockable)
            dev->accel2d_last_dst = src_alloc;
    }
    return S_OK;
}

static BOOLEAN umd_accel2d_is_lockable_alloc(G7_DEVICE *dev, D3DKMT_HANDLE h_sync) {
    if (!dev || !h_sync)
        return FALSE;
    for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
        for (UINT k = 0u; k < r->surf_count; ++k) {
            if (r->subs[k].has_km_alloc && r->subs[k].hAllocation == h_sync) {
                if (r->subs[k].app_locked || r->opened_shared)
                    return FALSE;
                return TRUE;
            }
        }
    }
    return FALSE;
}

static void umd_accel2d_wait_handle(G7_DEVICE *dev, D3DKMT_HANDLE h_sync) {
    if (!dev || (!dev->accel2d_caps && !dev->r3d.caps) || !h_sync ||
        !dev->cb.pfnLockCb || !dev->cb.pfnUnlockCb)
        return;
    /* Standard WDDM 1.1 VidSch fence wait without GPU-to-CPU pixel readback:
     * pfnLockCb(ReadOnly=1, DonotWait=0) blocks until every prior pfnRenderCb
     * referencing h_sync has retired in G7SubmitCommand on the GPU. */
    D3DDDICB_LOCK lock_cb;
    umd_zero(&lock_cb, sizeof(lock_cb));
    lock_cb.hAllocation = h_sync;
    lock_cb.Flags.LockEntire = 1u;
    lock_cb.Flags.ReadOnly = 1u;
    if (SUCCEEDED(dev->cb.pfnLockCb(dev->hRTDevice, &lock_cb))) {
        D3DDDICB_UNLOCK unlock_cb;
        unlock_cb.NumAllocations = 1u;
        unlock_cb.phAllocations = &h_sync;
        (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
    }
}

static void umd_accel2d_prepare_km_handle(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc) {
    if (!dev || !hAlloc)
        return;
    if (dev->r3d.caps) {
        umd_accel2d_wait_handle(dev, hAlloc);
        (void)umd_r3d_escape(dev, G7_3D_ESC_SYNC_READ, hAlloc, 0u, 0u);
    }
    if (dev->accel2d_caps) {
        umd_accel2d_wait_handle(dev, hAlloc);
        umd_accel2d_sync_read(dev, hAlloc);
    }
}

static void umd_accel2d_prepare_subres(G7_DEVICE *dev, G7_RESOURCE *res, UINT sub_idx) {
    if (!dev || !res || sub_idx >= res->surf_count)
        return;
    G7_SUBRES *sub = &res->subs[sub_idx];
    if (!sub->has_km_alloc || sub->app_locked)
        return;
    if (dev->r3d.caps) {
        if (!res->opened_shared) {
            umd_r3d_sync_read(dev, sub->hAllocation);
        } else {
            (void)umd_r3d_escape(dev, G7_3D_ESC_SYNC_READ, sub->hAllocation, 0u, 0u);
            sub->r3d_gpu_dirty = FALSE;
        }
    }
    if (dev->accel2d_caps) {
        if (!res->opened_shared)
            umd_accel2d_wait_handle(dev, sub->hAllocation);
        umd_accel2d_sync_read(dev, sub->hAllocation);
    }
}

/* Non-blocking VidSch fence poll for D3DQUERYTYPE_EVENT GetQueryData.
 * Returns TRUE once h_sync is retired (or destroyed/already locked),
 * FALSE if the GPU is still drawing to it. */
static BOOLEAN umd_poll_alloc_retired(G7_DEVICE *dev, D3DKMT_HANDLE h_sync) {
    if (!dev || !h_sync || !dev->cb.pfnLockCb || !dev->cb.pfnUnlockCb)
        return TRUE;
    if (!umd_accel2d_is_lockable_alloc(dev, h_sync))
        return TRUE;
    D3DDDICB_LOCK lock_cb;
    umd_zero(&lock_cb, sizeof(lock_cb));
    lock_cb.hAllocation = h_sync;
    lock_cb.Flags.LockEntire = 1u;
    lock_cb.Flags.ReadOnly = 1u;
    lock_cb.Flags.DonotWait = 1u;
    HRESULT hr = dev->cb.pfnLockCb(dev->hRTDevice, &lock_cb);
    if (hr == D3DDDIERR_WASSTILLDRAWING)
        return FALSE;
    if (SUCCEEDED(hr)) {
        D3DDDICB_UNLOCK unlock_cb;
        unlock_cb.NumAllocations = 1u;
        unlock_cb.phAllocations = &h_sync;
        (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
    }
    return TRUE;
}

static HRESULT umd_accel2d_emit_solid_rect(G7_DEVICE *dev,
                                           D3DKMT_HANDLE dst_alloc,
                                           BOOLEAN dst_is_xrgb,
                                           RECT r,
                                           UINT32 argb) {
    G7_RENDER_CMD_QUAD2D cmd;
    umd_zero(&cmd, sizeof(cmd));
    cmd.hdr.opcode = G7_RENDER_OP_QUAD2D;
    cmd.hdr.size_bytes = sizeof(cmd);
    cmd.hdr.flags = G7_2D_QUAD_IS_RECT | (dst_is_xrgb ? G7_2D_QUAD_DST_XRGB : 0u);
    cmd.clip_rect.left = (INT32)r.left;
    cmd.clip_rect.top = (INT32)r.top;
    cmd.clip_rect.right = (INT32)r.right;
    cmd.clip_rect.bottom = (INT32)r.bottom;
    cmd.v0_bits[0] = g7_2d_f32_to_bits((FLOAT)r.left);
    cmd.v0_bits[1] = g7_2d_f32_to_bits((FLOAT)r.top);
    cmd.v1_bits[0] = g7_2d_f32_to_bits((FLOAT)r.right);
    cmd.v1_bits[1] = g7_2d_f32_to_bits((FLOAT)r.top);
    cmd.v2_bits[0] = g7_2d_f32_to_bits((FLOAT)r.left);
    cmd.v2_bits[1] = g7_2d_f32_to_bits((FLOAT)r.bottom);
    cmd.const_argb = dst_is_xrgb ? (argb | 0xFF000000u) : argb;
    cmd.mul_rgba[0] = 256u;
    cmd.mul_rgba[1] = 256u;
    cmd.mul_rgba[2] = 256u;
    cmd.mul_rgba[3] = 256u;
    cmd.force_a = -1;
    cmd.mode = G7_2D_QUAD_MODE_SOLID;
    cmd.filter = G7_2D_FILTER_POINT;
    cmd.addr_u = G7_2D_ADDR_CLAMP;
    cmd.addr_v = G7_2D_ADDR_CLAMP;
    cmd.blend = G7_2D_BLEND_OPAQUE;
    return umd_accel2d_emit_op(dev, 0u, dst_alloc, &cmd, sizeof(cmd));
}

static HRESULT umd_accel2d_emit_stretch(G7_DEVICE *dev,
                                        G7_RESOURCE *src,
                                        UINT src_sub_idx,
                                        G7_RESOURCE *dst,
                                        UINT dst_sub_idx,
                                        RECT sr,
                                        RECT dr,
                                        BOOLEAN linear,
                                        BOOLEAN mirror_x,
                                        BOOLEAN mirror_y,
                                        BOOLEAN flush_now) {
    if (src_sub_idx >= src->surf_count || dst_sub_idx >= dst->surf_count)
        return E_INVALIDARG;
    G7_SUBRES *ss = &src->subs[src_sub_idx];
    G7_SUBRES *ds = &dst->subs[dst_sub_idx];
    if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top)
        return E_INVALIDARG;
    if (dr.left < 0 || dr.top < 0 || dr.right <= dr.left || dr.bottom <= dr.top)
        return E_INVALIDARG;
    if ((UINT)sr.right > ss->width || (UINT)sr.bottom > ss->height ||
        (UINT)dr.right > ds->width || (UINT)dr.bottom > ds->height)
        return E_INVALIDARG;

    G7_RENDER_CMD_STRETCH cmd;
    umd_zero(&cmd, sizeof(cmd));
    cmd.hdr.opcode = G7_RENDER_OP_STRETCH;
    cmd.hdr.size_bytes = sizeof(cmd);
    if (linear)
        cmd.hdr.flags |= G7_2D_BLT_LINEAR;
    if (mirror_x)
        cmd.hdr.flags |= G7_2D_BLT_MIRROR_X;
    if (mirror_y)
        cmd.hdr.flags |= G7_2D_BLT_MIRROR_Y;
    if (src->format == D3DDDIFMT_X8R8G8B8)
        cmd.hdr.flags |= G7_2D_BLT_SRC_XRGB | G7_2D_BLT_FORCE_OPAQUE;
    if (dst->format == D3DDDIFMT_X8R8G8B8)
        cmd.hdr.flags |= G7_2D_BLT_DST_XRGB | G7_2D_BLT_FORCE_OPAQUE;
    cmd.src_rect.left = (INT32)sr.left;
    cmd.src_rect.top = (INT32)sr.top;
    cmd.src_rect.right = (INT32)sr.right;
    cmd.src_rect.bottom = (INT32)sr.bottom;
    cmd.dst_rect.left = (INT32)dr.left;
    cmd.dst_rect.top = (INT32)dr.top;
    cmd.dst_rect.right = (INT32)dr.right;
    cmd.dst_rect.bottom = (INT32)dr.bottom;
    cmd.clip_rect = cmd.dst_rect;

    HRESULT hr = umd_accel2d_emit_op(dev, ss->hAllocation, ds->hAllocation, &cmd, sizeof(cmd));
    if (FAILED(hr))
        return hr;
    if (flush_now)
        return umd_flush_accel2d_batch(dev);
    return S_OK;
}

static UINT umd_render_max_rects(const G7_DEVICE *dev) {
    if (!dev || dev->cmd_buf_size < G7_RENDER_CMD_BYTES(1u))
        return 0u;
    UINT max_rects = (UINT)((dev->cmd_buf_size - sizeof(G7_RENDER_BLT_HDR)) /
                            sizeof(G7_RENDER_BLT_RECT));
    if (max_rects > G7_RENDER_MAX_RECTS)
        max_rects = G7_RENDER_MAX_RECTS;
    return max_rects;
}

static HRESULT umd_flush_pending_blts(G7_DEVICE *dev) {
    if (!dev)
        return E_INVALIDARG;
    if (dev->accel2d_batch.op_count > 0u) {
        HRESULT hr2d = umd_flush_accel2d_batch(dev);
        if (FAILED(hr2d))
            return hr2d;
    }
    UINT total = dev->pending_blts.rect_count;
    if (total == 0u)
        return S_OK;
    if (total > G7_RENDER_MAX_RECTS)
        total = G7_RENDER_MAX_RECTS;

    D3DKMT_HANDLE src_alloc = dev->pending_blts.src_alloc;
    D3DKMT_HANDLE dst_alloc = dev->pending_blts.dst_alloc;
    UINT force_opaque = dev->pending_blts.force_opaque;
    dev->pending_blts.rect_count = 0u;

    UINT offset = 0u;
    while (offset < total) {
        if (!dev->hContext || !dev->cb.pfnRenderCb ||
            !dev->cmd_buf || !dev->alloc_list || dev->alloc_list_size < 2u)
            return D3DDDIERR_INVALIDCALL;

        UINT max_rects = umd_render_max_rects(dev);
        if (max_rects == 0u)
            return D3DDDIERR_INVALIDCALL;

        UINT chunk = total - offset;
        if (chunk > max_rects)
            chunk = max_rects;

        UINT cmd_bytes = G7_RENDER_CMD_BYTES(chunk);
        G7_RENDER_BLT_HDR hdr;
        hdr.magic = G7_RENDER_MAGIC;
        hdr.opcode = G7_RENDER_OP_BLT;
        hdr.src_alloc_idx = 0u;
        hdr.dst_alloc_idx = 1u;
        hdr.force_opaque = force_opaque;
        hdr.rect_count = chunk;

        UINT8 *cmd_out = (UINT8 *)dev->cmd_buf;
        umd_copy(cmd_out, &hdr, sizeof(hdr));
        umd_copy(cmd_out + sizeof(hdr),
                 &dev->pending_blts.rects[offset],
                 (SIZE_T)chunk * sizeof(G7_RENDER_BLT_RECT));

        umd_zero(&dev->alloc_list[0], 2u * sizeof(D3DDDI_ALLOCATIONLIST));
        dev->alloc_list[0].hAllocation = src_alloc;
        dev->alloc_list[0].WriteOperation = 0u;
        dev->alloc_list[1].hAllocation = dst_alloc;
        dev->alloc_list[1].WriteOperation = 1u;

        D3DDDICB_RENDER rcb;
        umd_zero(&rcb, sizeof(rcb));
        rcb.CommandLength = cmd_bytes;
        rcb.CommandOffset = 0u;
        rcb.NumAllocations = 2u;
        rcb.NumPatchLocations = 0u;
        rcb.hContext = dev->hContext;

        HRESULT hr = dev->cb.pfnRenderCb(dev->hRTDevice, &rcb);
        if (FAILED(hr))
            return hr;

        dev->cmd_buf = rcb.pNewCommandBuffer;
        dev->cmd_buf_size = rcb.NewCommandBufferSize;
        dev->alloc_list = rcb.pNewAllocationList;
        dev->alloc_list_size = rcb.NewAllocationListSize;
        dev->patch_list = rcb.pNewPatchLocationList;
        dev->patch_list_size = rcb.NewPatchLocationListSize;

        offset += chunk;
    }
    return S_OK;
}

static HRESULT umd_submit_km_blt_1to1(G7_DEVICE *dev,
                                      D3DKMT_HANDLE src_alloc,
                                      D3DKMT_HANDLE dst_alloc,
                                      UINT force_opaque,
                                      const G7_RENDER_BLT_RECT *rect,
                                      BOOLEAN flush_now) {
    if (!dev || !rect || !src_alloc || !dst_alloc)
        return E_INVALIDARG;

    UINT max_rects = umd_render_max_rects(dev);
    if (max_rects == 0u)
        return D3DDDIERR_INVALIDCALL;

    if (dev->r3d.op_count > 0u) {
        HRESULT hr3 = umd_r3d_flush_batch(dev);
        if (FAILED(hr3))
            return hr3;
    }
    if (dev->pending_blts.rect_count > 0u) {
        if (dev->pending_blts.src_alloc != src_alloc ||
            dev->pending_blts.dst_alloc != dst_alloc ||
            dev->pending_blts.force_opaque != force_opaque ||
            dev->pending_blts.rect_count >= max_rects) {
            HRESULT hr = umd_flush_pending_blts(dev);
            if (FAILED(hr))
                return hr;
            max_rects = umd_render_max_rects(dev);
            if (max_rects == 0u)
                return D3DDDIERR_INVALIDCALL;
        }
    }

    if (dev->pending_blts.rect_count == 0u) {
        dev->pending_blts.src_alloc = src_alloc;
        dev->pending_blts.dst_alloc = dst_alloc;
        dev->pending_blts.force_opaque = force_opaque;
    }
    dev->pending_blts.rects[dev->pending_blts.rect_count++] = *rect;
    umd_r3d_invalidate_dst_alloc(dev, dst_alloc);

    if (flush_now || dev->pending_blts.rect_count >= max_rects)
        return umd_flush_pending_blts(dev);
    return S_OK;
}

typedef struct {
    D3DKMT_HANDLE hAllocation;
    UINT          width;
    UINT          height;
    UINT          pitch;
} G7_TEMP_KM_SURF;

static HRESULT umd_alloc_temp_km_surf(G7_DEVICE *dev, UINT width, UINT height,
                                      G7_TEMP_KM_SURF *out) {
    if (!dev || !out || !width || !height)
        return E_INVALIDARG;
    umd_zero(out, sizeof(*out));

    G7_KMD_SURFACE desc;
    umd_zero(&desc, sizeof(desc));
    desc.type = G7_KMD_STDALLOC_SHADOW;
    desc.width = width;
    desc.height = height;
    desc.pitch = width * 4u;
    desc.usage = 0u;
    desc.format = D3DDDIFMT_A8R8G8B8;
    if (!umd_valid_kmd_surface(&desc))
        return D3DDDIERR_OUTOFVIDEOMEMORY;

    D3DDDI_ALLOCATIONINFO alloc_info;
    umd_zero(&alloc_info, sizeof(alloc_info));
    alloc_info.pPrivateDriverData = &desc;
    alloc_info.PrivateDriverDataSize = sizeof(desc);
    alloc_info.VidPnSourceId = D3DDDI_ID_NOTAPPLICABLE;

    D3DDDICB_ALLOCATE alloc_cb;
    umd_zero(&alloc_cb, sizeof(alloc_cb));
    alloc_cb.hResource = NULL;
    alloc_cb.NumAllocations = 1u;
    alloc_cb.pAllocationInfo = &alloc_info;

    HRESULT hr = dev->cb.pfnAllocateCb(dev->hRTDevice, &alloc_cb);
    if (FAILED(hr))
        return hr;
    if (!alloc_info.hAllocation)
        return E_OUTOFMEMORY;

    out->hAllocation = alloc_info.hAllocation;
    out->width = width;
    out->height = height;
    out->pitch = desc.pitch;
    return S_OK;
}

static void umd_free_temp_km_surf(G7_DEVICE *dev, G7_TEMP_KM_SURF *surf) {
    if (!dev || !surf || !surf->hAllocation)
        return;
    (void)umd_flush_gpu(dev);
    D3DDDICB_DEALLOCATE dealloc_cb;
    umd_zero(&dealloc_cb, sizeof(dealloc_cb));
    dealloc_cb.hResource = NULL;
    dealloc_cb.NumAllocations = 1u;
    dealloc_cb.HandleList = &surf->hAllocation;
    (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &dealloc_cb);
    surf->hAllocation = 0u;
}

static HRESULT umd_lock_km_alloc(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc,
                                 BOOLEAN read_only, BOOLEAN write_only,
                                 BOOLEAN do_accel_sync, VOID **out_ptr) {
    if (!dev || !hAlloc || !out_ptr)
        return E_INVALIDARG;
    *out_ptr = NULL;

    if (do_accel_sync) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
        /* Retire VidSch DMA packets BEFORE calling HardwareAccess escape (never hold
         * pfnLockCb across pfnEscapeCb, which can trigger dxgmms1 0x10E violations). */
        umd_accel2d_prepare_km_handle(dev, hAlloc);
    }

    D3DDDICB_LOCK lock_cb;
    umd_zero(&lock_cb, sizeof(lock_cb));
    lock_cb.hAllocation = hAlloc;
    lock_cb.Flags.LockEntire = 1u;
    lock_cb.Flags.ReadOnly = read_only ? 1u : 0u;
    lock_cb.Flags.WriteOnly = write_only ? 1u : 0u;

    HRESULT hr = dev->cb.pfnLockCb(dev->hRTDevice, &lock_cb);
    if (FAILED(hr))
        return hr;
    if (!lock_cb.pData) {
        D3DDDICB_UNLOCK unlock_cb;
        unlock_cb.NumAllocations = 1u;
        unlock_cb.phAllocations = &hAlloc;
        (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
        return E_OUTOFMEMORY;
    }
    *out_ptr = lock_cb.pData;
    return S_OK;
}

static void umd_unlock_km_alloc(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc, BOOLEAN writable) {
    if (!dev || !hAlloc)
        return;
    D3DDDICB_UNLOCK unlock_cb;
    unlock_cb.NumAllocations = 1u;
    unlock_cb.phAllocations = &hAlloc;
    (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
    if (writable) {
        if (dev->r3d.caps)
            umd_r3d_mark_cpu_dirty(dev, hAlloc);
        if (dev->accel2d_caps)
            umd_accel2d_mark_cpu_dirty(dev, hAlloc);
    }
}
#endif

typedef struct {
    VOID   *ptr;
    UINT    pitch;
    UINT    width;
    UINT    height;
#ifdef G7_LAB_PS20
    UINT    depth;
    UINT    slice_pitch;
    BOOLEAN writable;
    BOOLEAN shadow_km;
    D3DKMT_HANDLE orig_hAllocation;
#endif
    BOOLEAN km_locked;
    D3DKMT_HANDLE hAllocation;
} G7_MAPPED_SUBRES;

static HRESULT umd_map_subres_ex(G7_DEVICE *dev, G7_RESOURCE *res, UINT sub_idx,
                                 BOOLEAN read_only, BOOLEAN write_only,
                                 BOOLEAN do_accel_sync, G7_MAPPED_SUBRES *out) {
    if (!dev || !res || !out || sub_idx >= res->surf_count)
        return D3DDDIERR_INVALIDCALL;

#ifdef G7_LAB_PS20
    if (do_accel_sync &&
        (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
         dev->r3d.op_count > 0u)) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
#else
    (void)do_accel_sync;
#endif

    G7_SUBRES *sub = &res->subs[sub_idx];
    umd_zero(out, sizeof(*out));
    out->width = sub->width;
    out->height = sub->height;
    out->pitch = sub->pitch;
#ifdef G7_LAB_PS20
    out->depth = sub->depth ? sub->depth : 1u;
    out->slice_pitch = sub->slice_pitch ? sub->slice_pitch : sub->byte_size;
    out->writable = !read_only;
#endif

    if (!sub->has_km_alloc) {
        if (!sub->sys_ptr)
            return D3DDDIERR_INVALIDCALL;
        out->ptr = sub->sys_ptr;
        return S_OK;
    }

    /* If the application currently holds a Lock on this subresource, reuse its VA. */
    if (sub->app_locked) {
        if (!sub->app_ptr)
            return D3DDDIERR_INVALIDCALL;
#ifdef G7_LAB_PS20
        if (!read_only)
            sub->app_lock_writable = TRUE;
#endif
        out->ptr = sub->app_ptr;
        return S_OK;
    }

#ifdef G7_LAB_PS20
    if (do_accel_sync && (dev->accel2d_caps || dev->r3d.caps))
        umd_accel2d_prepare_subres(dev, res, sub_idx);
#endif

    D3DDDICB_LOCK lock_cb;
    umd_zero(&lock_cb, sizeof(lock_cb));
    lock_cb.hAllocation = sub->hAllocation;
    lock_cb.Flags.LockEntire = 1u;
    lock_cb.Flags.ReadOnly = read_only ? 1u : 0u;
    lock_cb.Flags.WriteOnly = write_only ? 1u : 0u;

    HRESULT hr = dev->cb.pfnLockCb(dev->hRTDevice, &lock_cb);
#ifdef G7_LAB_PS20
    if (hr == E_INVALIDARG && res->opened_shared && dev->hContext &&
        umd_is_color32_format(res->format) && sub->width > 0u && sub->height > 0u) {
        /* Windows 8 / 8.1 dxgkrnl!DXGDEVICE::Lock rejects pfnLockCb with
         * STATUS_INVALID_PARAMETER (E_INVALIDARG) on non-owner opened shared
         * resources for hardware WDDM adapters. Bounce through a device-owned
         * shadow allocation via G7_RENDER_OP_BLT (pfnRenderCb), which dxgkrnl
         * permits for cross-process shared texture reads/writes. */
        G7_TEMP_KM_SURF tmp;
        HRESULT bhr = umd_alloc_temp_km_surf(dev, sub->width, sub->height, &tmp);
        if (SUCCEEDED(bhr)) {
            if (!write_only) {
                G7_RENDER_BLT_RECT r = { 0, 0, 0, 0, sub->width, sub->height };
                bhr = umd_submit_km_blt_1to1(dev, sub->hAllocation, tmp.hAllocation,
                                             0u, &r, TRUE);
            }
            VOID *tmp_ptr = NULL;
            if (SUCCEEDED(bhr))
                bhr = umd_lock_km_alloc(dev, tmp.hAllocation, read_only, write_only,
                                        do_accel_sync, &tmp_ptr);
            if (SUCCEEDED(bhr) && tmp_ptr) {
                out->ptr = tmp_ptr;
                out->pitch = tmp.pitch;
                out->km_locked = TRUE;
                out->hAllocation = tmp.hAllocation;
                out->shadow_km = TRUE;
                out->orig_hAllocation = sub->hAllocation;
                return S_OK;
            }
            umd_free_temp_km_surf(dev, &tmp);
        }
        return hr;
    }
#endif
    if (FAILED(hr))
        return hr;
    if (!lock_cb.pData) {
        D3DDDICB_UNLOCK unlock_cb;
        unlock_cb.NumAllocations = 1u;
        unlock_cb.phAllocations = &sub->hAllocation;
        (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
        return E_OUTOFMEMORY;
    }

    out->ptr = lock_cb.pData;
    out->km_locked = TRUE;
    out->hAllocation = sub->hAllocation;
    return S_OK;
}

static HRESULT umd_map_subres(G7_DEVICE *dev, G7_RESOURCE *res, UINT sub_idx,
                              BOOLEAN read_only, BOOLEAN write_only,
                              G7_MAPPED_SUBRES *out) {
    return umd_map_subres_ex(dev, res, sub_idx, read_only, write_only, TRUE, out);
}

static void umd_unmap_subres(G7_DEVICE *dev, G7_MAPPED_SUBRES *map) {
    if (!dev || !map || !map->km_locked)
        return;
    D3DDDICB_UNLOCK unlock_cb;
    unlock_cb.NumAllocations = 1u;
    unlock_cb.phAllocations = &map->hAllocation;
    (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
#ifdef G7_LAB_PS20
    if (map->writable) {
        if (dev->r3d.caps)
            umd_r3d_mark_cpu_dirty(dev, map->hAllocation);
        if (dev->accel2d_caps)
            umd_accel2d_mark_cpu_dirty(dev, map->hAllocation);
    }
    if (map->shadow_km) {
        if (map->writable && map->orig_hAllocation &&
            map->width > 0u && map->height > 0u) {
            G7_RENDER_BLT_RECT r = { 0, 0, 0, 0, map->width, map->height };
            (void)umd_submit_km_blt_1to1(dev, map->hAllocation, map->orig_hAllocation,
                                         0u, &r, TRUE);
        }
        G7_TEMP_KM_SURF tmp;
        umd_zero(&tmp, sizeof(tmp));
        tmp.hAllocation = map->hAllocation;
        umd_free_temp_km_surf(dev, &tmp);
        map->shadow_km = FALSE;
        map->orig_hAllocation = 0u;
    }
#endif
    map->km_locked = FALSE;
    map->ptr = NULL;
}

static BOOLEAN umd_clip_rect(RECT r, LONG min_x, LONG min_y, LONG max_x, LONG max_y, RECT *out) {
    if (r.left < min_x) r.left = min_x;
    if (r.top < min_y) r.top = min_y;
    if (r.right > max_x) r.right = max_x;
    if (r.bottom > max_y) r.bottom = max_y;
    if (r.left >= r.right || r.top >= r.bottom)
        return FALSE;
    *out = r;
    return TRUE;
}

static HRESULT APIENTRY G7UmdCreateResource(HANDLE hDevice, D3DDDIARG_CREATERESOURCE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !pData->pSurfList || pData->SurfCount == 0u ||
        pData->SurfCount > G7_MAX_SUBRESOURCES)
        return E_INVALIDARG;

    /* Reject unsupported resource classes honestly. */
    if (pData->MultisampleType != D3DDDIMULTISAMPLE_NONE &&
        pData->MultisampleType != D3DDDIMULTISAMPLE_NONMASKABLE)
        return D3DDDIERR_NOTAVAILABLE;
    if (pData->MultisampleType == D3DDDIMULTISAMPLE_NONMASKABLE && pData->MultisampleQuality > 0u)
        return D3DDDIERR_NOTAVAILABLE;
#ifndef G7_LAB_PS20
    if (pData->Flags.ZBuffer || pData->Flags.CubeMap || pData->Flags.Volume)
        return D3DDDIERR_NOTAVAILABLE;
#else
    if (pData->Flags.CubeMap && pData->Flags.Volume)
        return D3DDDIERR_NOTAVAILABLE;
#endif
    if (pData->Flags.Overlay || pData->Flags.Video || pData->Flags.CaptureBuffer ||
        pData->Flags.DecodeRenderTarget || pData->Flags.DecodeCompressedBuffer ||
        pData->Flags.VideoProcessRenderTarget || pData->Flags.AutogenMipmap ||
        pData->Flags.DMap || pData->Flags.RestrictedContent)
        return D3DDDIERR_NOTAVAILABLE;

    BOOLEAN is_linear = (pData->Flags.VertexBuffer || pData->Flags.IndexBuffer) ? TRUE : FALSE;
#ifdef G7_LAB_PS20
    BOOLEAN is_depth = (pData->Flags.ZBuffer || umd_is_depth_format(pData->Format)) ? TRUE : FALSE;
    BOOLEAN is_cube = pData->Flags.CubeMap ? TRUE : FALSE;
    BOOLEAN is_volume = pData->Flags.Volume ? TRUE : FALSE;
    UINT depth_bpp = 0u;
#else
    BOOLEAN is_depth = FALSE;
#endif
    if (is_linear) {
        if (is_depth || pData->Flags.SharedResource || pData->Flags.Primary ||
#ifdef G7_LAB_PS20
            is_cube || is_volume ||
#endif
            pData->SurfCount != 1u)
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Format != D3DDDIFMT_VERTEXDATA &&
            pData->Format != D3DDDIFMT_INDEX16 &&
            pData->Format != D3DDDIFMT_INDEX32 &&
            pData->Format != D3DDDIFMT_UNKNOWN)
            return D3DDDIERR_NOTAVAILABLE;
        UINT sz = pData->pSurfList[0].Width;
        if (sz == 0u || sz > G7_MAX_BUFFER_BYTES)
            return E_INVALIDARG;
#ifdef G7_LAB_PS20
    } else if (is_depth) {
        if (!pData->Flags.ZBuffer || !umd_is_depth_format(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.SharedResource || pData->Flags.Primary ||
            pData->Flags.Texture || pData->Flags.RenderTarget ||
            is_cube || is_volume || pData->SurfCount != 1u)
            return D3DDDIERR_NOTAVAILABLE;
        depth_bpp = umd_depth_bpp(pData->Format);
        UINT w = pData->pSurfList[0].Width;
        UINT h = pData->pSurfList[0].Height;
        if (!w || w > G7_KMD_MAX_DIM || !h || h > G7_KMD_MAX_DIM || depth_bpp == 0u)
            return D3DDDIERR_NOTAVAILABLE;
        if ((UINT64)w * (UINT64)depth_bpp * (UINT64)h > (UINT64)G7_KMD_MAX_SURFACE_BYTES)
            return D3DDDIERR_OUTOFVIDEOMEMORY;
    } else if (is_cube) {
        if (pData->Flags.Primary || pData->Flags.SharedResource || pData->Flags.ZBuffer)
            return D3DDDIERR_NOTAVAILABLE;
        if (!umd_format_supports_cube(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.RenderTarget && !umd_is_rt_format(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->SurfCount < 6u || (pData->SurfCount % 6u) != 0u)
            return D3DDDIERR_NOTAVAILABLE;
        UINT mips = pData->SurfCount / 6u;
        if (mips == 0u || mips > 12u)
            return D3DDDIERR_NOTAVAILABLE;
        UINT64 total_bytes = 0u;
        for (UINT face = 0u; face < 6u; face++) {
            for (UINT mip = 0u; mip < mips; mip++) {
                const D3DDDI_SURFACEINFO *si = &pData->pSurfList[face * mips + mip];
                UINT w = si->Width;
                UINT h = si->Height;
                if (!w || w != h || w > G7_KMD_MAX_TEX_DIM)
                    return D3DDDIERR_NOTAVAILABLE;
                if (face > 0u && w != pData->pSurfList[mip].Width)
                    return E_INVALIDARG;
                UINT64 slice = umd_format_slice_bytes(pData->Format, w, h);
                if (slice == 0u || slice > (UINT64)G7_MAX_VOLUME_BYTES - total_bytes)
                    return D3DDDIERR_OUTOFVIDEOMEMORY;
                total_bytes += slice;
            }
        }
    } else if (is_volume) {
        if (pData->Flags.Primary || pData->Flags.SharedResource ||
            pData->Flags.ZBuffer || pData->Flags.RenderTarget || pData->Flags.CubeMap)
            return D3DDDIERR_NOTAVAILABLE;
        if (!umd_format_supports_volume(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->SurfCount < 1u || pData->SurfCount > 9u)
            return D3DDDIERR_NOTAVAILABLE;
        UINT64 total_bytes = 0u;
        for (UINT k = 0u; k < pData->SurfCount; k++) {
            const D3DDDI_SURFACEINFO *si = &pData->pSurfList[k];
            UINT w = si->Width;
            UINT h = si->Height;
            UINT d = si->Depth ? si->Depth : 1u;
            if (!w || w > G7_MAX_VOLUME_EXTENT ||
                !h || h > G7_MAX_VOLUME_EXTENT ||
                d > G7_MAX_VOLUME_EXTENT)
                return D3DDDIERR_NOTAVAILABLE;
            UINT64 slice = umd_format_slice_bytes(pData->Format, w, h);
            if (slice == 0u || slice > ((UINT64)G7_MAX_VOLUME_BYTES - total_bytes) / (UINT64)d)
                return D3DDDIERR_OUTOFVIDEOMEMORY;
            total_bytes += slice * (UINT64)d;
        }
    } else {
        if (!umd_is_fl91_tex_format(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if ((pData->Flags.Primary || pData->Flags.SharedResource) &&
            !umd_is_color32_format(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.RenderTarget && !umd_is_rt_format(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.SharedResource && pData->SurfCount != 1u)
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.Primary && pData->SurfCount > 16u)
            return D3DDDIERR_NOTAVAILABLE;
        UINT max_dim = (pData->Flags.Texture && !pData->Flags.Primary &&
                        !pData->Flags.SharedResource)
                           ? G7_KMD_MAX_TEX_DIM
                           : G7_KMD_MAX_DIM;
        UINT64 total_bytes = 0u;
        for (UINT k = 0u; k < pData->SurfCount; k++) {
            UINT w = pData->pSurfList[k].Width;
            UINT h = pData->pSurfList[k].Height;
            if (!w || w > max_dim || !h || h > max_dim)
                return D3DDDIERR_NOTAVAILABLE;
            UINT64 slice = umd_format_slice_bytes(pData->Format, w, h);
            if (slice == 0u || slice > (UINT64)G7_KMD_MAX_SURFACE_BYTES ||
                slice > (UINT64)G7_MAX_VOLUME_BYTES - total_bytes)
                return D3DDDIERR_OUTOFVIDEOMEMORY;
            total_bytes += slice;
        }
    }
#else
    } else {
        if (!umd_is_color32_format(pData->Format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.SharedResource && pData->SurfCount != 1u)
            return D3DDDIERR_NOTAVAILABLE;
        for (UINT k = 0u; k < pData->SurfCount; k++) {
            UINT w = pData->pSurfList[k].Width;
            UINT h = pData->pSurfList[k].Height;
            if (!w || w > G7_KMD_MAX_DIM || !h || h > G7_KMD_MAX_DIM)
                return D3DDDIERR_NOTAVAILABLE;
            if ((UINT64)w * 4u * (UINT64)h > (UINT64)G7_KMD_MAX_SURFACE_BYTES)
                return D3DDDIERR_OUTOFVIDEOMEMORY;
        }
    }
#endif

    G7_RESOURCE *res = (G7_RESOURCE *)umd_alloc(sizeof(*res));
    if (!res)
        return E_OUTOFMEMORY;

    res->magic = G7_MAGIC_RESOURCE;
    res->hRTResource = pData->hResource;
    res->format = pData->Format;
    res->pool = pData->Pool;
    res->flags = pData->Flags;
    res->surf_count = pData->SurfCount;
    res->is_linear_buffer = is_linear;
    res->is_depth_stencil = is_depth;
#ifdef G7_LAB_PS20
    res->is_cubemap = is_cube;
    res->is_volume = is_volume;
    res->r3d_cpu_ver = 1u;
    if (is_cube) {
        res->mip_levels = pData->SurfCount / 6u;
    } else if (is_linear) {
        res->mip_levels = 1u;
    } else {
        UINT mips = pData->MipLevels ? pData->MipLevels : pData->SurfCount;
        if (mips > pData->SurfCount)
            mips = pData->SurfCount;
        if (mips == 0u)
            mips = 1u;
        res->mip_levels = mips;
    }

    BOOLEAN is_swapchain_km = (pData->Flags.Primary ||
                               (pData->Flags.RenderTarget && !pData->Flags.Texture))
                                  ? TRUE
                                  : FALSE;
    BOOLEAN need_km = (!is_linear && !is_depth && !is_cube && !is_volume &&
                       umd_is_color32_format(pData->Format) &&
                       (pData->SurfCount == 1u || is_swapchain_km) &&
                       pData->Pool != D3DDDIPOOL_SYSTEMMEM)
                          ? TRUE
                          : FALSE;
#else
    res->mip_levels = pData->MipLevels;
    BOOLEAN need_km = (!is_linear && !is_depth && pData->Pool != D3DDDIPOOL_SYSTEMMEM) ? TRUE : FALSE;
#endif

    for (UINT k = 0u; k < pData->SurfCount; k++) {
        const D3DDDI_SURFACEINFO *si = &pData->pSurfList[k];
        G7_SUBRES *sub = &res->subs[k];

        if (is_linear) {
            sub->width = si->Width;
            sub->height = 1u;
            sub->pitch = si->Width;
            sub->byte_size = si->Width;
#ifdef G7_LAB_PS20
            sub->depth = 1u;
            sub->slice_pitch = 0u;
#endif
            if (pData->Pool == D3DDDIPOOL_SYSTEMMEM && si->pSysMem) {
                sub->sys_ptr = (VOID *)(ULONG_PTR)si->pSysMem;
                sub->owns_sys_ptr = FALSE;
            } else {
                sub->sys_ptr = umd_alloc(sub->byte_size);
                if (!sub->sys_ptr) {
                    goto fail_oom;
                }
                sub->owns_sys_ptr = TRUE;
#ifdef G7_LAB_PS20
                if (si->pSysMem)
                    umd_copy(sub->sys_ptr, si->pSysMem, sub->byte_size);
#endif
            }
            continue;
        }

        sub->width = si->Width;
        sub->height = si->Height;

#ifdef G7_LAB_PS20
        if (is_depth) {
            UINT min_pitch = si->Width * depth_bpp;
            if (pData->Pool == D3DDDIPOOL_SYSTEMMEM && si->pSysMem) {
                UINT pitch = si->SysMemPitch ? si->SysMemPitch : min_pitch;
                if (pitch < min_pitch ||
                    (UINT64)pitch * (UINT64)si->Height > (UINT64)G7_KMD_MAX_SURFACE_BYTES)
                    goto fail_invalid;
                sub->pitch = pitch;
                sub->byte_size = pitch * si->Height;
                sub->depth = 1u;
                sub->slice_pitch = sub->byte_size;
                sub->sys_ptr = (VOID *)(ULONG_PTR)si->pSysMem;
                sub->owns_sys_ptr = FALSE;
            } else {
                sub->pitch = min_pitch;
                sub->byte_size = sub->pitch * si->Height;
                sub->depth = 1u;
                sub->slice_pitch = sub->byte_size;
                sub->sys_ptr = umd_alloc(sub->byte_size);
                if (!sub->sys_ptr)
                    goto fail_oom;
                sub->owns_sys_ptr = TRUE;
            }
            continue;
        }
#endif

        if (!need_km) {
#ifdef G7_LAB_PS20
            UINT min_pitch = umd_format_row_pitch(pData->Format, si->Width);
            UINT rows = umd_format_row_count(pData->Format, si->Height);
            UINT depth = is_volume ? (si->Depth ? si->Depth : 1u) : 1u;
            UINT64 min_slice64 = (UINT64)min_pitch * (UINT64)rows;
            if (min_pitch == 0u || rows == 0u || min_slice64 == 0u ||
                min_slice64 > (UINT64)G7_MAX_VOLUME_BYTES)
                goto fail_invalid;

            if (pData->Pool == D3DDDIPOOL_SYSTEMMEM && si->pSysMem) {
                UINT pitch = si->SysMemPitch ? si->SysMemPitch : min_pitch;
                if (pitch < min_pitch || (UINT64)pitch * (UINT64)rows > 0xFFFFFFFFull)
                    goto fail_invalid;
                UINT min_sp = pitch * rows;
                UINT slice_pitch = is_volume
                                       ? (si->SysMemSlicePitch ? si->SysMemSlicePitch : min_sp)
                                       : min_sp;
                if (slice_pitch < min_sp || (UINT64)slice_pitch * (UINT64)depth > 0xFFFFFFFFull)
                    goto fail_invalid;
                sub->pitch = pitch;
                sub->depth = depth;
                sub->slice_pitch = slice_pitch;
                sub->byte_size = slice_pitch * depth;
                sub->sys_ptr = (VOID *)(ULONG_PTR)si->pSysMem;
                sub->owns_sys_ptr = FALSE;
            } else {
                UINT slice_pitch = (UINT)min_slice64;
                if ((UINT64)slice_pitch * (UINT64)depth > (UINT64)G7_MAX_VOLUME_BYTES)
                    goto fail_invalid;
                sub->pitch = min_pitch;
                sub->depth = depth;
                sub->slice_pitch = slice_pitch;
                sub->byte_size = slice_pitch * depth;
                sub->sys_ptr = umd_alloc(sub->byte_size);
                if (!sub->sys_ptr)
                    goto fail_oom;
                sub->owns_sys_ptr = TRUE;
                if (si->pSysMem) {
                    UINT src_pitch = si->SysMemPitch ? si->SysMemPitch : min_pitch;
                    if (src_pitch < min_pitch || (UINT64)src_pitch * (UINT64)rows > 0xFFFFFFFFull)
                        goto fail_invalid;
                    UINT src_min_sp = src_pitch * rows;
                    UINT src_sp = is_volume
                                      ? (si->SysMemSlicePitch ? si->SysMemSlicePitch : src_min_sp)
                                      : src_min_sp;
                    if (src_sp < src_min_sp || (UINT64)src_sp * (UINT64)depth > 0xFFFFFFFFull)
                        goto fail_invalid;
                    const UINT8 *src_base = (const UINT8 *)si->pSysMem;
                    UINT8 *dst_base = (UINT8 *)sub->sys_ptr;
                    for (UINT z = 0u; z < depth; z++) {
                        const UINT8 *src_slice = src_base + (SIZE_T)z * (SIZE_T)src_sp;
                        UINT8 *dst_slice = dst_base + (SIZE_T)z * (SIZE_T)slice_pitch;
                        for (UINT y = 0u; y < rows; y++) {
                            umd_copy(dst_slice + (SIZE_T)y * (SIZE_T)min_pitch,
                                     src_slice + (SIZE_T)y * (SIZE_T)src_pitch,
                                     min_pitch);
                        }
                    }
                }
            }
#else
            /* D3DDDIPOOL_SYSTEMMEM surface: keep runtime pSysMem or allocate private heap buffer. */
            if (si->pSysMem) {
                UINT pitch = si->SysMemPitch ? si->SysMemPitch : (si->Width * 4u);
                if (pitch < si->Width * 4u)
                    goto fail_invalid;
                sub->pitch = pitch;
                sub->byte_size = pitch * si->Height;
                sub->sys_ptr = (VOID *)(ULONG_PTR)si->pSysMem;
                sub->owns_sys_ptr = FALSE;
            } else {
                sub->pitch = si->Width * 4u;
                sub->byte_size = sub->pitch * si->Height;
                sub->sys_ptr = umd_alloc(sub->byte_size);
                if (!sub->sys_ptr)
                    goto fail_oom;
                sub->owns_sys_ptr = TRUE;
            }
#endif
            continue;
        }

        /* Video-memory 2D surface: defer batch KM allocation until loop exit so
         * multi-buffer swapchains (e.g. Vista DWM flip chains) register all
         * subresources under one hKMResource in a single pfnAllocateCb call. */
        sub->pitch = pData->Flags.Primary ? ((si->Width * 4u + 63u) & ~63u) : (si->Width * 4u);
        sub->byte_size = sub->pitch * si->Height;
#ifdef G7_LAB_PS20
        sub->depth = 1u;
        sub->slice_pitch = sub->byte_size;
#endif
    }

    if (need_km) {
        G7_KMD_SURFACE *descs = (G7_KMD_SURFACE *)umd_alloc(sizeof(*descs) * pData->SurfCount);
        D3DDDI_ALLOCATIONINFO *alloc_infos =
            (D3DDDI_ALLOCATIONINFO *)umd_alloc(sizeof(*alloc_infos) * pData->SurfCount);
        if (!descs || !alloc_infos) {
            if (descs)
                umd_free(descs);
            if (alloc_infos)
                umd_free(alloc_infos);
            goto fail_oom;
        }
        for (UINT k = 0u; k < pData->SurfCount; k++) {
            const D3DDDI_SURFACEINFO *si = &pData->pSurfList[k];
            descs[k].type = pData->Flags.Primary ? G7_KMD_STDALLOC_SHAREDPRIMARY
                                                 : G7_KMD_STDALLOC_SHADOW;
            descs[k].width = si->Width;
            descs[k].height = si->Height;
            descs[k].pitch = res->subs[k].pitch;
            descs[k].usage = 0u;
            descs[k].format = pData->Format;
            descs[k].refresh = pData->RefreshRate;
            if (!umd_valid_kmd_surface(&descs[k])) {
                umd_free(descs);
                umd_free(alloc_infos);
                goto fail_invalid;
            }
            alloc_infos[k].pPrivateDriverData = &descs[k];
            alloc_infos[k].PrivateDriverDataSize = sizeof(descs[k]);
            if (pData->Flags.Primary) {
                alloc_infos[k].Flags.Primary = 1u;
                alloc_infos[k].VidPnSourceId = pData->VidPnSourceId;
            } else {
                alloc_infos[k].VidPnSourceId = D3DDDI_ID_NOTAPPLICABLE;
            }
        }

        D3DDDICB_ALLOCATE alloc_cb;
        umd_zero(&alloc_cb, sizeof(alloc_cb));
        alloc_cb.hResource = res->hRTResource;
        alloc_cb.NumAllocations = pData->SurfCount;
        alloc_cb.pAllocationInfo = alloc_infos;

        HRESULT hr = dev->cb.pfnAllocateCb(dev->hRTDevice, &alloc_cb);
        if (FAILED(hr)) {
            umd_free(descs);
            umd_free(alloc_infos);
            for (UINT j = 0u; j < pData->SurfCount; j++) {
                if (res->subs[j].owns_sys_ptr && res->subs[j].sys_ptr)
                    umd_free(res->subs[j].sys_ptr);
            }
            umd_free(res);
            return hr;
        }

        for (UINT k = 0u; k < pData->SurfCount; k++) {
            res->subs[k].hAllocation = alloc_infos[k].hAllocation;
            res->subs[k].has_km_alloc = TRUE;
        }
        res->hKMResource = alloc_cb.hKMResource;
        res->has_km_alloc = TRUE;
        umd_free(descs);
        umd_free(alloc_infos);

#ifdef G7_LAB_PS20
        for (UINT k = 0u; k < pData->SurfCount; k++) {
            const D3DDDI_SURFACEINFO *si = &pData->pSurfList[k];
            if (si->pSysMem) {
                UINT min_pitch = si->Width * 4u;
                UINT src_pitch = si->SysMemPitch ? si->SysMemPitch : min_pitch;
                if (src_pitch < min_pitch)
                    goto fail_invalid;
                G7_MAPPED_SUBRES dst_map;
                if (SUCCEEDED(umd_map_subres(dev, res, k, FALSE, TRUE, &dst_map))) {
                    const UINT8 *src_p = (const UINT8 *)si->pSysMem;
                    UINT8 *dst_p = (UINT8 *)dst_map.ptr;
                    for (UINT y = 0u; y < si->Height; y++) {
                        umd_copy(dst_p + (SIZE_T)y * (SIZE_T)dst_map.pitch,
                                 src_p + (SIZE_T)y * (SIZE_T)src_pitch,
                                 min_pitch);
                    }
                    umd_unmap_subres(dev, &dst_map);
                }
            }
        }
#endif
    }

    res->next = dev->resources;
    dev->resources = res;
    pData->hResource = (HANDLE)res;
    return S_OK;

fail_oom:
    for (UINT j = 0u; j < pData->SurfCount; j++) {
        if (res->subs[j].owns_sys_ptr && res->subs[j].sys_ptr)
            umd_free(res->subs[j].sys_ptr);
    }
    if (res->has_km_alloc) {
        D3DDDICB_DEALLOCATE dealloc_cb;
        umd_zero(&dealloc_cb, sizeof(dealloc_cb));
        dealloc_cb.hResource = res->hRTResource;
        (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &dealloc_cb);
    }
#ifdef G7_LAB_PS20
    if (res->r3d_res_id != 0u && dev->r3d.caps) {
        UINT32 rk = res->is_linear_buffer ? G7_3D_RES_KIND_BUF
                    : (res->is_depth_stencil ? G7_3D_RES_KIND_DEPTH
                    : (res->flags.Texture ? G7_3D_RES_KIND_TEX : G7_3D_RES_KIND_RT));
        umd_r3d_discard_res(dev, rk, res->r3d_res_id);
        if (dev->r3d.bound_ds_id == res->r3d_res_id)
            dev->r3d.bound_ds_id = 0u;
    }
#endif
    umd_free(res);
    return E_OUTOFMEMORY;

fail_invalid:
    for (UINT j = 0u; j < pData->SurfCount; j++) {
        if (res->subs[j].owns_sys_ptr && res->subs[j].sys_ptr)
            umd_free(res->subs[j].sys_ptr);
    }
    if (res->has_km_alloc) {
        D3DDDICB_DEALLOCATE dealloc_cb;
        umd_zero(&dealloc_cb, sizeof(dealloc_cb));
        dealloc_cb.hResource = res->hRTResource;
        (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &dealloc_cb);
    }
#ifdef G7_LAB_PS20
    if (res->r3d_res_id != 0u && dev->r3d.caps) {
        UINT32 rk = res->is_linear_buffer ? G7_3D_RES_KIND_BUF
                    : (res->is_depth_stencil ? G7_3D_RES_KIND_DEPTH
                    : (res->flags.Texture ? G7_3D_RES_KIND_TEX : G7_3D_RES_KIND_RT));
        umd_r3d_discard_res(dev, rk, res->r3d_res_id);
        if (dev->r3d.bound_ds_id == res->r3d_res_id)
            dev->r3d.bound_ds_id = 0u;
    }
#endif
    umd_free(res);
    return E_INVALIDARG;
}

static HRESULT APIENTRY G7UmdOpenResource(HANDLE hDevice, D3DDDIARG_OPENRESOURCE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !pData->pOpenAllocationInfo ||
        pData->NumAllocations == 0u || pData->NumAllocations > G7_MAX_SUBRESOURCES)
        return E_INVALIDARG;

    G7_RESOURCE *res = (G7_RESOURCE *)umd_alloc(sizeof(*res));
    if (!res)
        return E_OUTOFMEMORY;

    res->magic = G7_MAGIC_RESOURCE;
    res->hRTResource = pData->hResource;
    res->hKMResource = pData->hKMResource;
    res->pool = D3DDDIPOOL_VIDEOMEMORY;
    res->mip_levels = 1u;
    res->surf_count = pData->NumAllocations;
    res->has_km_alloc = TRUE;
    res->opened_shared = TRUE;
    res->flags.SharedResource = 1u;

    for (UINT k = 0u; k < pData->NumAllocations; k++) {
        const D3DDDI_OPENALLOCATIONINFO *oi = &pData->pOpenAllocationInfo[k];
        if (!oi->pPrivateDriverData || oi->PrivateDriverDataSize != sizeof(G7_KMD_SURFACE)) {
            umd_free(res);
            return D3DDDIERR_INVALIDCALL;
        }
        G7_KMD_SURFACE desc;
        umd_copy(&desc, oi->pPrivateDriverData, sizeof(desc));
        if (!umd_valid_kmd_surface(&desc)) {
            umd_free(res);
            return D3DDDIERR_INVALIDCALL;
        }
        if (k == 0u) {
            res->format = desc.format;
#ifdef G7_LAB_PS20
            if (pData->Flags.AlphaOverride && res->format == D3DDDIFMT_A8R8G8B8)
                res->format = D3DDDIFMT_X8R8G8B8;
#endif
            if (desc.type == G7_KMD_STDALLOC_SHAREDPRIMARY)
                res->flags.Primary = 1u;
        }
        G7_SUBRES *sub = &res->subs[k];
        sub->hAllocation = oi->hAllocation;
        sub->width = desc.width;
        sub->height = desc.height;
        sub->pitch = desc.pitch;
        sub->byte_size = desc.pitch * desc.height;
#ifdef G7_LAB_PS20
        sub->depth = 1u;
        sub->slice_pitch = sub->byte_size;
#endif
        sub->has_km_alloc = TRUE;
    }

    res->next = dev->resources;
    dev->resources = res;
    pData->hResource = (HANDLE)res;
    return S_OK;
}

static void umd_unbind_resource(G7_PIPELINE_STATE *st, G7_RESOURCE *res) {
    for (UINT i = 0u; i < G7_MAX_TEX_STAGES; i++) {
        if (st->textures[i] == res)
            st->textures[i] = NULL;
    }
    for (UINT i = 0u; i < G7_MAX_STREAMS; i++) {
        if (!st->streams[i].is_um && st->streams[i].vb == res)
            st->streams[i].vb = NULL;
    }
    if (!st->indices.is_um && st->indices.ib == res)
        st->indices.ib = NULL;
}

static HRESULT APIENTRY G7UmdDestroyResource(HANDLE hDevice, HANDLE hResource) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (!hResource)
        return S_OK;

#ifdef G7_LAB_PS20
    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u)
        (void)umd_flush_gpu(dev);
#endif

    G7_RESOURCE **pp = &dev->resources;
    G7_RESOURCE *res = NULL;
    while (*pp) {
        if ((HANDLE)(*pp) == hResource && (*pp)->magic == G7_MAGIC_RESOURCE) {
            res = *pp;
            *pp = res->next;
            break;
        }
        pp = &(*pp)->next;
    }
    if (!res)
        return D3DDDIERR_INVALIDHANDLE;

    /* Detach any active pipeline references to this resource. */
    if (dev->rt0 == res) {
        dev->rt0 = NULL;
        dev->rt0_sub = 0u;
    }
    if (dev->ds == res) {
        dev->ds = NULL;
        dev->ds_sub = 0u;
    }
    umd_unbind_resource(&dev->state, res);
    for (G7_STATEBLOCK *sb = dev->stateblocks; sb; sb = sb->next)
        umd_unbind_resource(&sb->state, res);

    /* Unlock any lingering app locks on kernel allocations before deallocation. */
    for (UINT k = 0u; k < res->surf_count; k++) {
        G7_SUBRES *sub = &res->subs[k];
#ifdef G7_LAB_PS20
        if (sub->has_km_alloc && sub->hAllocation == dev->accel2d_last_dst)
            dev->accel2d_last_dst = 0u;
        if (sub->has_km_alloc && sub->hAllocation == dev->r3d.last_dst)
            dev->r3d.last_dst = 0u;
        if (sub->has_km_alloc && sub->hAllocation == dev->r3d.bound_rt_alloc)
            dev->r3d.bound_rt_alloc = 0u;
        if (sub->has_km_alloc) {
            for (G7_QUERY *q = dev->queries; q; q = q->next) {
                if (q->r3d_sync_alloc == sub->hAllocation)
                    q->r3d_sync_alloc = 0u;
                if (q->a2d_sync_alloc == sub->hAllocation)
                    q->a2d_sync_alloc = 0u;
            }
        }
#endif
        if (sub->has_km_alloc && sub->app_locked) {
            D3DDDICB_UNLOCK unlock_cb;
            unlock_cb.NumAllocations = 1u;
            unlock_cb.phAllocations = &sub->hAllocation;
            (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
            sub->app_locked = 0u;
            sub->app_ptr = NULL;
        }
        if (sub->owns_sys_ptr && sub->sys_ptr) {
            umd_free(sub->sys_ptr);
            sub->sys_ptr = NULL;
        }
    }

    if (res->has_km_alloc) {
        D3DDDICB_DEALLOCATE dealloc_cb;
        umd_zero(&dealloc_cb, sizeof(dealloc_cb));
        dealloc_cb.hResource = res->hRTResource;
        (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &dealloc_cb);
    }
#ifdef G7_LAB_PS20
    if (res->r3d_res_id != 0u && dev->r3d.caps) {
        UINT32 rk = res->is_linear_buffer ? G7_3D_RES_KIND_BUF
                    : (res->is_depth_stencil ? G7_3D_RES_KIND_DEPTH
                    : (res->flags.Texture ? G7_3D_RES_KIND_TEX : G7_3D_RES_KIND_RT));
        umd_r3d_discard_res(dev, rk, res->r3d_res_id);
        if (dev->r3d.bound_ds_id == res->r3d_res_id)
            dev->r3d.bound_ds_id = 0u;
    }
#endif

    res->magic = 0u;
    umd_free(res);
    return S_OK;
}

static HRESULT APIENTRY G7UmdLock(HANDLE hDevice, D3DDDIARG_LOCK *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || pData->SubResourceIndex >= res->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

#ifdef G7_LAB_PS20
    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
#endif

    G7_SUBRES *sub = &res->subs[pData->SubResourceIndex];

    /* Preallocated runtime system memory lock: synchronization notification only. */
    if (pData->Flags.NotifyOnly) {
        sub->app_locked++;
        return S_OK;
    }

    /* Validate requested sub-range / sub-area / sub-box BEFORE acquiring any kernel lock. */
    SIZE_T byte_offset = 0u;
    if (res->is_linear_buffer) {
        if (pData->Flags.RangeValid) {
            if (pData->Range.Offset > sub->byte_size ||
                pData->Range.Size > sub->byte_size - pData->Range.Offset)
                return E_INVALIDARG;
            byte_offset = (SIZE_T)pData->Range.Offset;
        }
#ifdef G7_LAB_PS20
    } else if (res->is_volume) {
        if (pData->Flags.AreaValid)
            return E_INVALIDARG;
        if (pData->Flags.BoxValid) {
            UINT depth = sub->depth ? sub->depth : 1u;
            if (pData->Box.Left >= pData->Box.Right || pData->Box.Right > sub->width ||
                pData->Box.Top >= pData->Box.Bottom || pData->Box.Bottom > sub->height ||
                pData->Box.Front >= pData->Box.Back || pData->Box.Back > depth)
                return E_INVALIDARG;
            UINT bpp = umd_format_texel_bytes(res->format);
            if (bpp == 0u)
                return D3DDDIERR_INVALIDCALL;
            UINT sp = sub->slice_pitch ? sub->slice_pitch : sub->byte_size;
            byte_offset = (SIZE_T)pData->Box.Front * (SIZE_T)sp +
                          (SIZE_T)pData->Box.Top * (SIZE_T)sub->pitch +
                          (SIZE_T)pData->Box.Left * (SIZE_T)bpp;
        }
    } else {
        if (pData->Flags.BoxValid)
            return E_INVALIDARG;
        if (pData->Flags.AreaValid) {
            if (pData->Area.left < 0 || pData->Area.top < 0 ||
                (UINT)pData->Area.left >= sub->width || (UINT)pData->Area.top >= sub->height)
                return E_INVALIDARG;
            if (umd_is_dxt_format(res->format)) {
                if (((UINT)pData->Area.left & 3u) != 0u || ((UINT)pData->Area.top & 3u) != 0u)
                    return E_INVALIDARG;
                UINT block_bytes = umd_format_block_bytes(res->format);
                if (block_bytes == 0u)
                    return D3DDDIERR_INVALIDCALL;
                byte_offset = (SIZE_T)((UINT)pData->Area.top / 4u) * (SIZE_T)sub->pitch +
                              (SIZE_T)((UINT)pData->Area.left / 4u) * (SIZE_T)block_bytes;
            } else {
                UINT bpp = res->is_depth_stencil ? umd_depth_bpp(res->format)
                                                 : umd_format_texel_bytes(res->format);
                if (bpp == 0u)
                    return D3DDDIERR_INVALIDCALL;
                byte_offset = (SIZE_T)pData->Area.top * (SIZE_T)sub->pitch +
                              (SIZE_T)pData->Area.left * (SIZE_T)bpp;
            }
        }
    }
#else
    } else {
        if (pData->Flags.AreaValid) {
            if (pData->Area.left < 0 || pData->Area.top < 0 ||
                (UINT)pData->Area.left >= sub->width || (UINT)pData->Area.top >= sub->height)
                return E_INVALIDARG;
            UINT bpp = 4u;
            byte_offset = (SIZE_T)pData->Area.top * (SIZE_T)sub->pitch +
                          (SIZE_T)pData->Area.left * (SIZE_T)bpp;
        }
    }
#endif

    VOID *base_ptr = NULL;

    if (!sub->has_km_alloc) {
        if (!sub->sys_ptr)
            return D3DDDIERR_INVALIDCALL;
        base_ptr = sub->sys_ptr;
        sub->app_ptr = base_ptr;
        sub->app_locked++;
#ifdef G7_LAB_PS20
        if (!pData->Flags.ReadOnly) {
            sub->app_lock_writable = TRUE;
            res->r3d_cpu_ver++;
        }
#endif
    } else {
        if (sub->app_locked) {
            base_ptr = sub->app_ptr;
            sub->app_locked++;
#ifdef G7_LAB_PS20
            if (!pData->Flags.ReadOnly)
                sub->app_lock_writable = TRUE;
#endif
        } else {
#ifdef G7_LAB_PS20
            /* Retire VidSch DMA packets BEFORE calling HardwareAccess escape (never hold
             * pfnLockCb across pfnEscapeCb). */
            if (!pData->Flags.DoNotWait) {
                umd_accel2d_prepare_subres(dev, res, pData->SubResourceIndex);
            } else {
                if (dev->r3d.caps && sub->r3d_gpu_dirty) {
                    (void)umd_r3d_escape(dev, G7_3D_ESC_SYNC_READ, sub->hAllocation, 0u, 0u);
                    sub->r3d_gpu_dirty = FALSE;
                }
                if (dev->accel2d_caps)
                    umd_accel2d_sync_read(dev, sub->hAllocation);
            }
#endif
            D3DDDICB_LOCK lock_cb;
            umd_zero(&lock_cb, sizeof(lock_cb));
            lock_cb.hAllocation = sub->hAllocation;
            lock_cb.Flags.LockEntire = 1u;
            lock_cb.Flags.ReadOnly = pData->Flags.ReadOnly;
            lock_cb.Flags.WriteOnly = pData->Flags.WriteOnly;
            lock_cb.Flags.DonotWait = pData->Flags.DoNotWait;
            lock_cb.Flags.IgnoreSync = pData->Flags.NoOverwrite;

            HRESULT hr = dev->cb.pfnLockCb(dev->hRTDevice, &lock_cb);
            if (FAILED(hr))
                return hr;
            if (!lock_cb.pData) {
                D3DDDICB_UNLOCK unlock_cb;
                unlock_cb.NumAllocations = 1u;
                unlock_cb.phAllocations = &sub->hAllocation;
                (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
                return E_OUTOFMEMORY;
            }
            base_ptr = lock_cb.pData;
            sub->app_ptr = base_ptr;
            sub->app_locked = 1u;
#ifdef G7_LAB_PS20
            sub->app_lock_writable = pData->Flags.ReadOnly ? FALSE : TRUE;
#endif
        }
    }

    pData->pSurfData = (UINT8 *)base_ptr + byte_offset;
    if (res->is_linear_buffer) {
        pData->Pitch = sub->byte_size;
        pData->SlicePitch = 0u;
    } else {
        pData->Pitch = sub->pitch;
#ifdef G7_LAB_PS20
        pData->SlicePitch = sub->slice_pitch ? sub->slice_pitch : sub->byte_size;
#else
        pData->SlicePitch = sub->byte_size;
#endif
    }

    return S_OK;
}

static HRESULT APIENTRY G7UmdUnlock(HANDLE hDevice, CONST D3DDDIARG_UNLOCK *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || pData->SubResourceIndex >= res->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

    G7_SUBRES *sub = &res->subs[pData->SubResourceIndex];
    if (pData->Flags.NotifyOnly) {
        if (sub->app_locked > 0u)
            sub->app_locked--;
        return S_OK;
    }

    if (sub->app_locked == 0u)
        return S_OK;

    sub->app_locked--;
    if (sub->app_locked == 0u) {
        sub->app_ptr = NULL;
        if (sub->has_km_alloc) {
            D3DDDICB_UNLOCK unlock_cb;
            unlock_cb.NumAllocations = 1u;
            unlock_cb.phAllocations = &sub->hAllocation;
            HRESULT hr = dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
#ifdef G7_LAB_PS20
            if (sub->app_lock_writable) {
                if (dev->r3d.caps)
                    umd_r3d_mark_cpu_dirty(dev, sub->hAllocation);
                if (dev->accel2d_caps)
                    umd_accel2d_mark_cpu_dirty(dev, sub->hAllocation);
                res->r3d_cpu_ver++;
            }
            sub->app_lock_writable = FALSE;
#endif
            return hr;
        }
#ifdef G7_LAB_PS20
        else if (sub->app_lock_writable) {
            res->r3d_cpu_ver++;
            sub->app_lock_writable = FALSE;
        }
#endif
    }
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetPriority(HANDLE hDevice, CONST D3DDDIARG_SETPRIORITY *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res)
        return D3DDDIERR_INVALIDHANDLE;
    if (!res->has_km_alloc)
        return S_OK;

    D3DKMT_HANDLE handles[G7_MAX_SUBRESOURCES];
    UINT prios[G7_MAX_SUBRESOURCES];
    UINT n = 0u;
    for (UINT k = 0u; k < res->surf_count; k++) {
        if (res->subs[k].has_km_alloc) {
            handles[n] = res->subs[k].hAllocation;
            prios[n] = pData->Priority;
            n++;
        }
    }
    if (n == 0u)
        return S_OK;

    D3DDDICB_SETPRIORITY cb;
    umd_zero(&cb, sizeof(cb));
    cb.NumAllocations = n;
    cb.HandleList = handles;
    cb.pPriorities = prios;
    return dev->cb.pfnSetPriorityCb(dev->hRTDevice, &cb);
}

static HRESULT APIENTRY
G7UmdQueryResourceResidency(HANDLE hDevice, CONST D3DDDIARG_QUERYRESOURCERESIDENCY *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !pData->pHandleList || pData->NumResources == 0u)
        return E_INVALIDARG;

    for (UINT i = 0u; i < pData->NumResources; i++) {
        G7_RESOURCE *res = umd_find_resource(dev, pData->pHandleList[i]);
        if (!res)
            return D3DDDIERR_INVALIDHANDLE;
        if (!res->has_km_alloc)
            continue;
        D3DDDI_RESIDENCYSTATUS status[G7_MAX_SUBRESOURCES];
        D3DDDICB_QUERYRESIDENCY cb;
        umd_zero(&cb, sizeof(cb));
        cb.hResource = res->hRTResource;
        cb.pResidencyStatus = status;
        HRESULT hr = dev->cb.pfnQueryResidencyCb(dev->hRTDevice, &cb);
        if (FAILED(hr))
            return hr;
        for (UINT k = 0u; k < res->surf_count; k++) {
            if (status[k] == D3DDDI_RESIDENCYSTATUS_NOTRESIDENT)
                return S_NOT_RESIDENT;
            if (status[k] == D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY)
                return S_RESIDENT_IN_SHARED_MEMORY;
        }
    }
    return S_OK;
}

static HRESULT APIENTRY G7UmdGetPitch(HANDLE hDevice, D3DDDIARG_GETPITCH *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || pData->SubResourceIndex >= res->surf_count)
        return D3DDDIERR_INVALIDHANDLE;
    pData->Pitch = res->subs[pData->SubResourceIndex].pitch;
    return S_OK;
}

static HRESULT APIENTRY
G7UmdResolveSharedResource(HANDLE hDevice, CONST D3DDDIARG_RESOLVESHAREDRESOURCE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res)
        return D3DDDIERR_INVALIDHANDLE;
#ifdef G7_LAB_PS20
    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u)
        return umd_flush_gpu(dev);
#endif
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetDisplayMode(HANDLE hDevice, CONST D3DDDIARG_SETDISPLAYMODE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || pData->SubResourceIndex >= res->surf_count ||
        !res->subs[pData->SubResourceIndex].has_km_alloc)
        return D3DDDIERR_INVALIDCALL;

    D3DDDICB_SETDISPLAYMODE cb;
    umd_zero(&cb, sizeof(cb));
    cb.hPrimaryAllocation = res->subs[pData->SubResourceIndex].hAllocation;
    return dev->cb.pfnSetDisplayModeCb(dev->hRTDevice, &cb);
}

static HRESULT APIENTRY G7UmdFlush(HANDLE hDevice) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
#ifdef G7_LAB_PS20
    return umd_flush_gpu(dev);
#else
    /* All rendering completes synchronously on CPU; never call pfnRenderCb (G7Render is unsupported). */
    return S_OK;
#endif
}

static HRESULT APIENTRY G7UmdPresent(HANDLE hDevice, CONST D3DDDIARG_PRESENT *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !dev->hContext)
        return E_INVALIDARG;

#ifdef G7_LAB_PS20
    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
#endif

    D3DKMT_HANDLE h_src = 0u;
    D3DKMT_HANDLE h_dst = 0u;
#ifdef G7_LAB_PS20
    G7_RESOURCE *src_res = NULL;
#endif

    if (pData->hSrcResource) {
        G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
        if (!src || src->is_linear_buffer || src->is_depth_stencil ||
#ifdef G7_LAB_PS20
            src->is_volume || src->is_cubemap || !umd_is_color32_format(src->format) ||
#endif
            pData->SrcSubResourceIndex >= src->surf_count)
            return D3DDDIERR_INVALIDHANDLE;
        G7_SUBRES *sub = &src->subs[pData->SrcSubResourceIndex];
        if (!sub->has_km_alloc)
            return D3DDDIERR_INVALIDCALL;
        if (sub->app_locked)
            return D3DDDIERR_CANTRENDERLOCKEDALLOCATION;
        h_src = sub->hAllocation;
#ifdef G7_LAB_PS20
        src_res = src;
#endif
    } else if (!pData->Flags.ColorFill) {
        return E_INVALIDARG;
    }

    if (pData->hDstResource) {
        G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
        if (!dst || dst->is_linear_buffer || dst->is_depth_stencil ||
#ifdef G7_LAB_PS20
            dst->is_volume || dst->is_cubemap || !umd_is_color32_format(dst->format) ||
#endif
            pData->DstSubResourceIndex >= dst->surf_count)
            return D3DDDIERR_INVALIDHANDLE;
        G7_SUBRES *sub = &dst->subs[pData->DstSubResourceIndex];
        if (!sub->has_km_alloc)
            return D3DDDIERR_INVALIDCALL;
        if (sub->app_locked)
            return D3DDDIERR_CANTRENDERLOCKEDALLOCATION;
        h_dst = sub->hAllocation;
    }

#ifdef G7_LAB_PS20
    /* With G7_2D_CAP_ZEROCOPY_SCANOUT, per-batch SYNC_AFTER is omitted on
     * Primary VRAM draws and FlipOnVSyncMmIo=1 flips run SetVidPnSourceAddress
     * at DIRQL (where KMD cannot issue SYNC_TO_CPU). On compact modes
     * (<= 1280x1024, e.g. 800x600 GDI/GetPixel verification), sync the flipped
     * primary back to BAR0 VRAM at PASSIVE_LEVEL so direct Win32k/GDI screen
     * reads stay coherent. On HiDPI / native panel modes (e.g. 1728x1117 and
     * 3456x2234, 7.7-30.9 MiB/frame), skip the synchronous per-flip readback
     * stall so Direct-to-GOP Zero-Copy flips stay zero-stall at 60-120 Hz;
     * explicit G7UmdLock still syncs on demand. */
    if (src_res && h_src != 0u && h_dst == 0u && pData->Flags.Flip &&
        (dev->accel2d_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u) {
        G7_SUBRES *flip_sub = &src_res->subs[pData->SrcSubResourceIndex];
        if (flip_sub->width <= 1280u && flip_sub->height <= 1024u) {
            umd_accel2d_prepare_subres(dev, src_res, pData->SrcSubResourceIndex);
        }
    }
#endif

    D3DDDICB_PRESENT cb;
    umd_zero(&cb, sizeof(cb));
    cb.hSrcAllocation = h_src;
    cb.hDstAllocation = h_dst;
    cb.hContext = dev->hContext;
    cb.BroadcastContextCount = 0u;

    /* Forward directly to dxgkrnl / G7Present and return its exact HRESULT. */
    return dev->cb.pfnPresentCb(dev->hRTDevice, &cb);
}

static void umd_fill_rect32(UINT8 *base, UINT pitch, RECT r, UINT32 color) {
    UINT w = (UINT)(r.right - r.left);
    for (LONG y = r.top; y < r.bottom; y++) {
        UINT32 *row = (UINT32 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
        for (UINT x = 0u; x < w; x++)
            row[x] = color;
    }
}

#ifdef G7_LAB_PS20
static UINT16 umd_argb_to_rgb565(UINT32 argb) {
    UINT r = (argb >> 16u) & 0xFFu;
    UINT g = (argb >> 8u) & 0xFFu;
    UINT b = argb & 0xFFu;
    return (UINT16)(((r >> 3u) << 11u) | ((g >> 2u) << 5u) | (b >> 3u));
}

static void umd_fill_rect16(UINT8 *base, UINT pitch, RECT r, UINT16 color) {
    UINT w = (UINT)(r.right - r.left);
    for (LONG y = r.top; y < r.bottom; y++) {
        UINT16 *row = (UINT16 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
        for (UINT x = 0u; x < w; x++)
            row[x] = color;
    }
}
#endif

static HRESULT APIENTRY G7UmdColorFill(HANDLE hDevice, CONST D3DDDIARG_COLORFILL *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || res->is_linear_buffer || res->is_depth_stencil ||
#ifdef G7_LAB_PS20
        res->is_volume ||
#endif
        pData->SubResourceIndex >= res->surf_count)
        return D3DDDIERR_INVALIDHANDLE;
#ifdef G7_LAB_PS20
    if (!umd_is_rt_format(res->format))
        return D3DDDIERR_NOTAVAILABLE;
    {
        G7_SUBRES *sub = &res->subs[pData->SubResourceIndex];
        if (umd_is_color32_format(res->format) &&
            !res->is_cubemap && !res->is_volume &&
            (dev->accel2d_caps & G7_2D_CAP_QUAD2D) != 0u &&
            pData->SubResourceIndex < res->surf_count &&
            sub->has_km_alloc && !sub->app_locked &&
            !(sub->width == 128u && sub->height == 128u)) {
            RECT clipped;
            if (umd_clip_rect(pData->DstRect, 0, 0, (LONG)sub->width,
                              (LONG)sub->height, &clipped)) {
                HRESULT hr2d = umd_accel2d_emit_solid_rect(
                    dev, sub->hAllocation,
                    (res->format == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE,
                    clipped, (UINT32)pData->Color);
                if (SUCCEEDED(hr2d))
                    return S_OK;
            } else {
                return S_OK;
            }
        }
    }
#endif

    G7_MAPPED_SUBRES map;
    HRESULT hr = umd_map_subres(dev, res, pData->SubResourceIndex, FALSE, TRUE, &map);
    if (FAILED(hr))
        return hr;

    RECT clipped;
    if (umd_clip_rect(pData->DstRect, 0, 0, (LONG)map.width, (LONG)map.height, &clipped)) {
#ifdef G7_LAB_PS20
        if (res->format == D3DDDIFMT_R5G6B5) {
            umd_fill_rect16((UINT8 *)map.ptr, map.pitch, clipped,
                            umd_argb_to_rgb565((UINT32)pData->Color));
        } else
#endif
        {
            UINT32 color = (UINT32)pData->Color;
            if (res->format == D3DDDIFMT_X8R8G8B8)
                color |= 0xFF000000u;
            umd_fill_rect32((UINT8 *)map.ptr, map.pitch, clipped, color);
        }
    }

    umd_unmap_subres(dev, &map);
#ifdef G7_LAB_PS20
    res->r3d_cpu_ver++;
#endif
    return S_OK;
}

#ifdef G7_LAB_PS20
static HRESULT APIENTRY G7UmdDepthFill(HANDLE hDevice, CONST D3DDDIARG_DEPTHFILL *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || res->is_linear_buffer || !res->is_depth_stencil ||
        pData->SubResourceIndex >= res->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

    G7_MAPPED_SUBRES map;
    HRESULT hr = umd_map_subres(dev, res, pData->SubResourceIndex, FALSE, TRUE, &map);
    if (FAILED(hr))
        return hr;

    RECT clipped;
    if (umd_clip_rect(pData->DstRect, 0, 0, (LONG)map.width, (LONG)map.height, &clipped)) {
        umd_depth_fill_rect((UINT8 *)map.ptr, map.pitch, res->format, clipped, pData->Depth);
    }

    umd_unmap_subres(dev, &map);
    return S_OK;
}
#endif

static HRESULT APIENTRY G7UmdClear(HANDLE hDevice, CONST D3DDDIARG_CLEAR *pData,
                                   UINT NumRect, CONST RECT *pRect) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

#ifndef G7_LAB_PS20
    /* Honestly reject depth/stencil clear since no Z/stencil buffer is supported. */
    if (pData->Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL))
        return D3DDDIERR_NOTAVAILABLE;
    if (!(pData->Flags & D3DCLEAR_TARGET))
        return S_OK;
    if (!dev->rt0 || dev->rt0_sub >= dev->rt0->surf_count)
        return D3DDDIERR_INVALIDCALL;

    G7_MAPPED_SUBRES map;
    HRESULT hr = umd_map_subres(dev, dev->rt0, dev->rt0_sub, FALSE, TRUE, &map);
    if (FAILED(hr))
        return hr;

    RECT bounds = { 0, 0, (LONG)map.width, (LONG)map.height };
    if (dev->state.has_viewport) {
        RECT vp = {
            (LONG)dev->state.viewport.X,
            (LONG)dev->state.viewport.Y,
            (LONG)(dev->state.viewport.X + dev->state.viewport.Width),
            (LONG)(dev->state.viewport.Y + dev->state.viewport.Height),
        };
        if (!umd_clip_rect(vp, 0, 0, (LONG)map.width, (LONG)map.height, &bounds)) {
            umd_unmap_subres(dev, &map);
            return S_OK;
        }
    }
    if (dev->state.rs[D3DDDIRS_SCISSORTESTENABLE] && dev->state.has_scissor) {
        if (!umd_clip_rect(dev->state.scissor, bounds.left, bounds.top,
                           bounds.right, bounds.bottom, &bounds)) {
            umd_unmap_subres(dev, &map);
            return S_OK;
        }
    }

    UINT32 color = (UINT32)pData->FillColor;
    if (dev->rt0->format == D3DDDIFMT_X8R8G8B8)
        color |= 0xFF000000u;

    if (NumRect == 0u || !pRect) {
        umd_fill_rect32((UINT8 *)map.ptr, map.pitch, bounds, color);
    } else {
        for (UINT i = 0u; i < NumRect; i++) {
            RECT r;
            if (umd_clip_rect(pRect[i], bounds.left, bounds.top,
                              bounds.right, bounds.bottom, &r))
                umd_fill_rect32((UINT8 *)map.ptr, map.pitch, r, color);
        }
    }

    umd_unmap_subres(dev, &map);
    return S_OK;
#else
    BOOLEAN clear_color = (pData->Flags & D3DCLEAR_TARGET) ? TRUE : FALSE;
    BOOLEAN clear_z = (pData->Flags & D3DCLEAR_ZBUFFER) ? TRUE : FALSE;
    BOOLEAN clear_s = (pData->Flags & D3DCLEAR_STENCIL) ? TRUE : FALSE;
    if (!clear_color && !clear_z && !clear_s)
        return S_OK;

    if (clear_color && (!dev->rt0 || dev->rt0_sub >= dev->rt0->surf_count ||
                        dev->rt0->is_volume || !umd_is_rt_format(dev->rt0->format)))
        return D3DDDIERR_INVALIDCALL;
    if (clear_z || clear_s) {
        if (!dev->ds || dev->ds_sub >= dev->ds->surf_count || !dev->ds->is_depth_stencil)
            return D3DDDIERR_INVALIDCALL;
        if (clear_s && !umd_depth_has_stencil(dev->ds->format))
            return D3DDDIERR_INVALIDCALL;
    }

    if ((dev->r3d.caps & G7_3D_CAP_RENDER3D) != 0u) {
        HRESULT r3d_hr = S_OK;
        if (umd_r3d_try_clear(dev, pData, NumRect, pRect, &r3d_hr))
            return r3d_hr;
    }

    if (clear_color) {
        G7_SUBRES *rt_sub = &dev->rt0->subs[dev->rt0_sub];
        if (umd_is_color32_format(dev->rt0->format) &&
            !dev->rt0->is_cubemap && !dev->rt0->is_volume &&
            (dev->accel2d_caps & G7_2D_CAP_QUAD2D) != 0u &&
            dev->rt0_sub < dev->rt0->surf_count &&
            rt_sub->has_km_alloc && !rt_sub->app_locked &&
            !(rt_sub->width == 128u && rt_sub->height == 128u)) {
            RECT bounds = { 0, 0, (LONG)rt_sub->width, (LONG)rt_sub->height };
            BOOLEAN non_empty = TRUE;
            if (dev->state.has_viewport) {
                RECT vp = {
                    (LONG)dev->state.viewport.X,
                    (LONG)dev->state.viewport.Y,
                    (LONG)(dev->state.viewport.X + dev->state.viewport.Width),
                    (LONG)(dev->state.viewport.Y + dev->state.viewport.Height),
                };
                non_empty = umd_clip_rect(vp, 0, 0, (LONG)rt_sub->width,
                                          (LONG)rt_sub->height, &bounds);
            }
            if (non_empty && dev->state.rs[D3DDDIRS_SCISSORTESTENABLE] && dev->state.has_scissor) {
                non_empty = umd_clip_rect(dev->state.scissor, bounds.left, bounds.top,
                                          bounds.right, bounds.bottom, &bounds);
            }
            BOOLEAN gpu_ok = TRUE;
            if (non_empty) {
                BOOLEAN is_xrgb = (dev->rt0->format == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE;
                UINT32 color = (UINT32)pData->FillColor;
                if (NumRect == 0u || !pRect) {
                    if (FAILED(umd_accel2d_emit_solid_rect(dev, rt_sub->hAllocation,
                                                           is_xrgb, bounds, color)))
                        gpu_ok = FALSE;
                } else {
                    for (UINT i = 0u; i < NumRect; i++) {
                        RECT r;
                        if (umd_clip_rect(pRect[i], bounds.left, bounds.top,
                                          bounds.right, bounds.bottom, &r)) {
                            if (FAILED(umd_accel2d_emit_solid_rect(dev, rt_sub->hAllocation,
                                                                   is_xrgb, r, color))) {
                                gpu_ok = FALSE;
                                break;
                            }
                        }
                    }
                }
            }
            if (gpu_ok)
                goto clear_done_color;
        }

        G7_MAPPED_SUBRES map;
        HRESULT hr = umd_map_subres(dev, dev->rt0, dev->rt0_sub, FALSE, TRUE, &map);
        if (FAILED(hr))
            return hr;

        RECT bounds = { 0, 0, (LONG)map.width, (LONG)map.height };
        BOOLEAN non_empty = TRUE;
        if (dev->state.has_viewport) {
            RECT vp = {
                (LONG)dev->state.viewport.X,
                (LONG)dev->state.viewport.Y,
                (LONG)(dev->state.viewport.X + dev->state.viewport.Width),
                (LONG)(dev->state.viewport.Y + dev->state.viewport.Height),
            };
            non_empty = umd_clip_rect(vp, 0, 0, (LONG)map.width, (LONG)map.height, &bounds);
        }
        if (non_empty && dev->state.rs[D3DDDIRS_SCISSORTESTENABLE] && dev->state.has_scissor) {
            non_empty = umd_clip_rect(dev->state.scissor, bounds.left, bounds.top,
                                      bounds.right, bounds.bottom, &bounds);
        }

        if (non_empty) {
            if (dev->rt0->format == D3DDDIFMT_R5G6B5) {
                UINT16 c16 = umd_argb_to_rgb565((UINT32)pData->FillColor);
                if (NumRect == 0u || !pRect) {
                    umd_fill_rect16((UINT8 *)map.ptr, map.pitch, bounds, c16);
                } else {
                    for (UINT i = 0u; i < NumRect; i++) {
                        RECT r;
                        if (umd_clip_rect(pRect[i], bounds.left, bounds.top,
                                          bounds.right, bounds.bottom, &r))
                            umd_fill_rect16((UINT8 *)map.ptr, map.pitch, r, c16);
                    }
                }
            } else {
                UINT32 color = (UINT32)pData->FillColor;
                if (dev->rt0->format == D3DDDIFMT_X8R8G8B8)
                    color |= 0xFF000000u;

                if (NumRect == 0u || !pRect) {
                    umd_fill_rect32((UINT8 *)map.ptr, map.pitch, bounds, color);
                } else {
                    for (UINT i = 0u; i < NumRect; i++) {
                        RECT r;
                        if (umd_clip_rect(pRect[i], bounds.left, bounds.top,
                                          bounds.right, bounds.bottom, &r))
                            umd_fill_rect32((UINT8 *)map.ptr, map.pitch, r, color);
                    }
                }
            }
        }
        umd_unmap_subres(dev, &map);
    }
clear_done_color:

    if (clear_z || clear_s) {
        G7_MAPPED_SUBRES ds_map;
        HRESULT hr = umd_map_subres(dev, dev->ds, dev->ds_sub, FALSE, FALSE, &ds_map);
        if (FAILED(hr))
            return hr;

        RECT bounds = { 0, 0, (LONG)ds_map.width, (LONG)ds_map.height };
        BOOLEAN non_empty = TRUE;
        if (dev->state.has_viewport) {
            RECT vp = {
                (LONG)dev->state.viewport.X,
                (LONG)dev->state.viewport.Y,
                (LONG)(dev->state.viewport.X + dev->state.viewport.Width),
                (LONG)(dev->state.viewport.Y + dev->state.viewport.Height),
            };
            non_empty = umd_clip_rect(vp, 0, 0, (LONG)ds_map.width, (LONG)ds_map.height, &bounds);
        }
        if (non_empty && dev->state.rs[D3DDDIRS_SCISSORTESTENABLE] && dev->state.has_scissor) {
            non_empty = umd_clip_rect(dev->state.scissor, bounds.left, bounds.top,
                                      bounds.right, bounds.bottom, &bounds);
        }

        if (non_empty) {
            if (NumRect == 0u || !pRect) {
                umd_depth_clear_rect((UINT8 *)ds_map.ptr, ds_map.pitch, dev->ds->format,
                                     bounds, clear_z, pData->FillDepth,
                                     clear_s, pData->FillStencil);
            } else {
                for (UINT i = 0u; i < NumRect; i++) {
                    RECT r;
                    if (umd_clip_rect(pRect[i], bounds.left, bounds.top,
                                      bounds.right, bounds.bottom, &r))
                        umd_depth_clear_rect((UINT8 *)ds_map.ptr, ds_map.pitch, dev->ds->format,
                                             r, clear_z, pData->FillDepth,
                                             clear_s, pData->FillStencil);
                }
            }
        }
        umd_unmap_subres(dev, &ds_map);
    }

    return S_OK;
#endif
}

#ifdef G7_LAB_PS20
/* Bilinear StretchRect / Blt failure modes & invariants:
 * 1. Right/bottom edge or 1x1 source OOB read: clamp source coordinate into
 *    [0, src_len - 1] inside SrcRect, clamp i1 < src_len and weight <= 256.
 * 2. Half-texel shift or mirror inversion error: map destination pixel center
 *    ((mirror ? dst_len - 1 - i : i) + 0.5) * (src_len / dst_len) - 0.5.
 * 3. Overlapping self-blit feedback: copy SrcRect to scratch when same_sub.
 * 4. Undefined X channel leaking on X8R8G8B8 -> A8R8G8B8: force opaque 0xFF
 *    alpha whenever either source or destination is X8R8G8B8.
 * 5. Channel overflow or rounding bias: weights sum to 65536 (256 * 256),
 *    max weighted channel sum 255 * 65536 fits in UINT32, round via +32768 >> 16.
 * 6. Unsupported Linear combinations: reject Linear on depth/stencil or with
 *    SrcColorKey honestly via D3DDDIERR_NOTAVAILABLE. */
static void umd_blt_linear_axis(UINT dst_idx, UINT dst_len, UINT src_len,
                                BOOLEAN mirror, double scale,
                                UINT *out_i0, UINT *out_i1, UINT *out_w) {
    double center = (mirror ? (double)(dst_len - 1u - dst_idx) : (double)dst_idx) + 0.5;
    double pos = center * scale - 0.5;
    if (pos <= 0.0 || src_len <= 1u) {
        *out_i0 = 0u;
        *out_i1 = 0u;
        *out_w = 0u;
        return;
    }
    double max_pos = (double)(src_len - 1u);
    if (pos >= max_pos) {
        *out_i0 = src_len - 1u;
        *out_i1 = src_len - 1u;
        *out_w = 0u;
        return;
    }
    UINT i0 = (UINT)pos;
    UINT i1 = (i0 + 1u < src_len) ? (i0 + 1u) : (src_len - 1u);
    UINT w = (UINT)((pos - (double)i0) * 256.0 + 0.5);
    if (w > 256u)
        w = 256u;
    *out_i0 = i0;
    *out_i1 = i1;
    *out_w = w;
}

/* Precompute X-axis bilinear taps per 256-px strip (1.5 KiB stack < 4 KiB __chkstk)
 * and blend RB/GA channel pairs in pure integer math with exact +32768 >> 16 rounding. */
#define G7_BLT_LINEAR_STRIP 256u

static __declspec(noinline) void
umd_blt_linear_color32(const UINT8 *src_base, UINT src_pitch, LONG src_ox, LONG src_oy,
                       UINT sw, UINT sh,
                       UINT8 *dst_base, UINT dst_pitch, LONG dst_ox, LONG dst_oy,
                       UINT dw, UINT dh,
                       BOOLEAN mirror_x, BOOLEAN mirror_y, UINT32 alpha_or) {
    /* G7_KMD_MAX_DIM <= 4096, so x0/x1/wx fit cleanly in UINT16. */
    UINT16 sx0[G7_BLT_LINEAR_STRIP];
    UINT16 sx1[G7_BLT_LINEAR_STRIP];
    UINT16 swx[G7_BLT_LINEAR_STRIP];
    double scale_x = (double)sw / (double)dw;
    double scale_y = (double)sh / (double)dh;

    for (UINT x_base = 0u; x_base < dw; x_base += G7_BLT_LINEAR_STRIP) {
        UINT strip_w = dw - x_base;
        if (strip_w > G7_BLT_LINEAR_STRIP)
            strip_w = G7_BLT_LINEAR_STRIP;

        for (UINT i = 0u; i < strip_w; i++) {
            UINT x0 = 0u, x1 = 0u, wx = 0u;
            umd_blt_linear_axis(x_base + i, dw, sw, mirror_x, scale_x, &x0, &x1, &wx);
            sx0[i] = (UINT16)x0;
            sx1[i] = (UINT16)x1;
            swx[i] = (UINT16)wx;
        }

        for (UINT y = 0u; y < dh; y++) {
            UINT y0 = 0u, y1 = 0u, wy = 0u;
            umd_blt_linear_axis(y, dh, sh, mirror_y, scale_y, &y0, &y1, &wy);
            UINT32 iwy = 256u - wy;
            const UINT32 *row0 =
                (const UINT32 *)(src_base + (SIZE_T)(src_oy + (LONG)y0) * (SIZE_T)src_pitch) +
                src_ox;
            UINT32 *dst_strip =
                (UINT32 *)(dst_base + (SIZE_T)(dst_oy + (LONG)y) * (SIZE_T)dst_pitch) +
                dst_ox + x_base;

            if (wy == 0u) {
                for (UINT i = 0u; i < strip_w; i++) {
                    UINT32 wx = swx[i];
                    UINT32 iwx = 256u - wx;
                    UINT32 p00 = row0[sx0[i]];
                    UINT32 p10 = row0[sx1[i]];
                    UINT32 rb = ((p00 & 0x00FF00FFu) * iwx + (p10 & 0x00FF00FFu) * wx +
                                 0x00800080u) >> 8u;
                    UINT32 ga = ((p00 >> 8u) & 0x00FF00FFu) * iwx +
                                ((p10 >> 8u) & 0x00FF00FFu) * wx + 0x00800080u;
                    dst_strip[i] = (rb & 0x00FF00FFu) | (ga & 0xFF00FF00u) | alpha_or;
                }
            } else {
                const UINT32 *row1 =
                    (const UINT32 *)(src_base + (SIZE_T)(src_oy + (LONG)y1) * (SIZE_T)src_pitch) +
                    src_ox;
                if (alpha_or) {
                    for (UINT i = 0u; i < strip_w; i++) {
                        UINT32 x0 = sx0[i];
                        UINT32 x1 = sx1[i];
                        UINT32 wx = swx[i];
                        UINT32 iwx = 256u - wx;
                        UINT32 p00 = row0[x0];
                        UINT32 p10 = row0[x1];
                        UINT32 p01 = row1[x0];
                        UINT32 p11 = row1[x1];

                        UINT32 rb0 = (p00 & 0x00FF00FFu) * iwx + (p10 & 0x00FF00FFu) * wx;
                        UINT32 rb1 = (p01 & 0x00FF00FFu) * iwx + (p11 & 0x00FF00FFu) * wx;
                        UINT32 g0  = ((p00 >> 8u) & 0xFFu) * iwx + ((p10 >> 8u) & 0xFFu) * wx;
                        UINT32 g1  = ((p01 >> 8u) & 0xFFu) * iwx + ((p11 >> 8u) & 0xFFu) * wx;

                        UINT64 rb0_64 = (UINT64)(rb0 & 0xFFFFu) | ((UINT64)(rb0 >> 16u) << 32u);
                        UINT64 rb1_64 = (UINT64)(rb1 & 0xFFFFu) | ((UINT64)(rb1 >> 16u) << 32u);
                        UINT64 rb = rb0_64 * (UINT64)iwy + rb1_64 * (UINT64)wy +
                                    0x0000800000008000ull;
                        UINT32 g = (g0 * iwy + g1 * wy + 32768u) >> 16u;

                        dst_strip[i] = 0xFF000000u |
                                       ((UINT32)(rb >> 32u) & 0x00FF0000u) |
                                       (g << 8u) |
                                       ((UINT32)(rb >> 16u) & 0x000000FFu);
                    }
                } else {
                    for (UINT i = 0u; i < strip_w; i++) {
                        UINT32 x0 = sx0[i];
                        UINT32 x1 = sx1[i];
                        UINT32 wx = swx[i];
                        UINT32 iwx = 256u - wx;
                        UINT32 p00 = row0[x0];
                        UINT32 p10 = row0[x1];
                        UINT32 p01 = row1[x0];
                        UINT32 p11 = row1[x1];

                        UINT32 rb0 = (p00 & 0x00FF00FFu) * iwx + (p10 & 0x00FF00FFu) * wx;
                        UINT32 rb1 = (p01 & 0x00FF00FFu) * iwx + (p11 & 0x00FF00FFu) * wx;
                        UINT32 ga0 = ((p00 >> 8u) & 0x00FF00FFu) * iwx +
                                     ((p10 >> 8u) & 0x00FF00FFu) * wx;
                        UINT32 ga1 = ((p01 >> 8u) & 0x00FF00FFu) * iwx +
                                     ((p11 >> 8u) & 0x00FF00FFu) * wx;

                        UINT64 rb0_64 = (UINT64)(rb0 & 0xFFFFu) | ((UINT64)(rb0 >> 16u) << 32u);
                        UINT64 rb1_64 = (UINT64)(rb1 & 0xFFFFu) | ((UINT64)(rb1 >> 16u) << 32u);
                        UINT64 ga0_64 = (UINT64)(ga0 & 0xFFFFu) | ((UINT64)(ga0 >> 16u) << 32u);
                        UINT64 ga1_64 = (UINT64)(ga1 & 0xFFFFu) | ((UINT64)(ga1 >> 16u) << 32u);

                        UINT64 rb = rb0_64 * (UINT64)iwy + rb1_64 * (UINT64)wy +
                                    0x0000800000008000ull;
                        UINT64 ga = ga0_64 * (UINT64)iwy + ga1_64 * (UINT64)wy +
                                    0x0000800000008000ull;

                        dst_strip[i] = ((UINT32)(ga >> 24u) & 0xFF000000u) |
                                       ((UINT32)(rb >> 32u) & 0x00FF0000u) |
                                       ((UINT32)(ga >> 8u)  & 0x0000FF00u) |
                                       ((UINT32)(rb >> 16u) & 0x000000FFu);
                    }
                }
            }
        }
    }
}
#endif

static HRESULT umd_blt_2d_mapped(const UINT8 *src_ptr, UINT src_pitch_in, D3DDDIFORMAT src_fmt,
                                 RECT sr,
                                 UINT8 *dst_ptr, UINT dst_pitch, D3DDDIFORMAT dst_fmt,
                                 RECT dr,
                                 BOOLEAN same_sub,
                                 BOOLEAN mirror_x, BOOLEAN mirror_y,
                                 BOOLEAN src_ckey, UINT32 ckey,
                                 BOOLEAN linear) {
#ifndef G7_LAB_PS20
    (void)linear;
#endif
    UINT sw = (UINT)(sr.right - sr.left);
    UINT sh = (UINT)(sr.bottom - sr.top);
    UINT dw = (UINT)(dr.right - dr.left);
    UINT dh = (UINT)(dr.bottom - dr.top);
    UINT32 alpha_or = (dst_fmt == D3DDDIFMT_X8R8G8B8 ||
                       src_fmt == D3DDDIFMT_X8R8G8B8)
                          ? 0xFF000000u
                          : 0u;

    /* Fast path: 1:1 non-mirrored, non-colorkey copy with overlap safety.
     * At 1:1 scale, texel-center linear sampling is identical to exact copy. */
    if (sw == dw && sh == dh && !mirror_x && !mirror_y && !src_ckey) {
        BOOLEAN reverse_y = (same_sub && dr.top > sr.top) ? TRUE : FALSE;
        for (UINT line = 0u; line < dh; line++) {
            UINT y = reverse_y ? (dh - 1u - line) : line;
            const UINT32 *src_row =
                (const UINT32 *)(src_ptr +
                                 (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)src_pitch_in) + sr.left;
            UINT32 *dst_row =
                (UINT32 *)(dst_ptr +
                           (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dst_pitch) + dr.left;
            if (alpha_or == 0u) {
                umd_move(dst_row, src_row, (SIZE_T)dw * 4u);
            } else if (same_sub && dr.top == sr.top && dr.left > sr.left) {
                for (UINT x = dw; x > 0u; x--)
                    dst_row[x - 1u] = src_row[x - 1u] | alpha_or;
            } else {
                for (UINT x = 0u; x < dw; x++)
                    dst_row[x] = src_row[x] | alpha_or;
            }
        }
        return S_OK;
    }

    /* General path: point or bilinear stretch, mirror, and/or src color key.
     * If blitting within the same subresource with transform, copy source rect first. */
    UINT32 *scratch = NULL;
    const UINT8 *src_base = src_ptr;
    UINT src_pitch = src_pitch_in;
    LONG src_ox = sr.left;
    LONG src_oy = sr.top;

    if (same_sub) {
        SIZE_T scratch_bytes = (SIZE_T)sw * (SIZE_T)sh * 4u;
        scratch = (UINT32 *)umd_alloc(scratch_bytes);
        if (!scratch)
            return E_OUTOFMEMORY;
        for (UINT y = 0u; y < sh; y++) {
            const UINT32 *src_row =
                (const UINT32 *)(src_ptr +
                                 (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)src_pitch_in) + sr.left;
            umd_copy(scratch + (SIZE_T)y * (SIZE_T)sw, src_row, (SIZE_T)sw * 4u);
        }
        src_base = (const UINT8 *)scratch;
        src_pitch = sw * 4u;
        src_ox = 0;
        src_oy = 0;
    }

#ifdef G7_LAB_PS20
    if (linear && !src_ckey && (sw != dw || sh != dh)) {
        umd_blt_linear_color32(src_base, src_pitch, src_ox, src_oy, sw, sh,
                               dst_ptr, dst_pitch, dr.left, dr.top, dw, dh,
                               mirror_x, mirror_y, alpha_or);
    } else
#endif
    {
        UINT32 ckey_rgb = ckey & 0x00FFFFFFu;
        for (UINT y = 0u; y < dh; y++) {
            UINT sy = (UINT)(((UINT64)y * (UINT64)sh) / (UINT64)dh);
            if (mirror_y)
                sy = sh - 1u - sy;
            const UINT32 *src_row =
                (const UINT32 *)(src_base + (SIZE_T)(src_oy + (LONG)sy) * (SIZE_T)src_pitch) +
                src_ox;
            UINT32 *dst_row =
                (UINT32 *)(dst_ptr + (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dst_pitch) +
                dr.left;
            for (UINT x = 0u; x < dw; x++) {
                UINT sx = (UINT)(((UINT64)x * (UINT64)sw) / (UINT64)dw);
                if (mirror_x)
                    sx = sw - 1u - sx;
                UINT32 px = src_row[sx];
                if (src_ckey && ((px & 0x00FFFFFFu) == ckey_rgb))
                    continue;
                dst_row[x] = px | alpha_or;
            }
        }
    }

    if (scratch)
        umd_free(scratch);
    return S_OK;
}

static HRESULT umd_blt_2d(G7_DEVICE *dev,
                          G7_RESOURCE *src_res, UINT src_sub, RECT sr,
                          G7_RESOURCE *dst_res, UINT dst_sub, RECT dr,
                          BOOLEAN mirror_x, BOOLEAN mirror_y,
                          BOOLEAN src_ckey, UINT32 ckey,
                          BOOLEAN linear) {
    if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top)
        return E_INVALIDARG;
    if (dr.left < 0 || dr.top < 0 || dr.right <= dr.left || dr.bottom <= dr.top)
        return E_INVALIDARG;

    G7_SUBRES *ss = &src_res->subs[src_sub];
    G7_SUBRES *ds = &dst_res->subs[dst_sub];
    if ((UINT)sr.right > ss->width || (UINT)sr.bottom > ss->height ||
        (UINT)dr.right > ds->width || (UINT)dr.bottom > ds->height)
        return E_INVALIDARG;

    BOOLEAN same_sub = (src_res == dst_res && src_sub == dst_sub) ? TRUE : FALSE;

#ifdef G7_LAB_PS20
    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
    if (dev->accel2d_caps || dev->r3d.caps) {
        umd_accel2d_prepare_subres(dev, dst_res, dst_sub);
        if (!same_sub)
            umd_accel2d_prepare_subres(dev, src_res, src_sub);
    }
#endif

    G7_MAPPED_SUBRES smap, dmap;
    HRESULT hr = umd_map_subres_ex(dev, dst_res, dst_sub, same_sub ? FALSE : FALSE,
                                   same_sub ? FALSE : TRUE, FALSE, &dmap);
    if (FAILED(hr))
        return hr;

    if (same_sub) {
        smap = dmap;
        smap.km_locked = FALSE;
    } else {
        hr = umd_map_subres_ex(dev, src_res, src_sub, TRUE, FALSE, FALSE, &smap);
        if (FAILED(hr)) {
            umd_unmap_subres(dev, &dmap);
            return hr;
        }
    }

    hr = umd_blt_2d_mapped((const UINT8 *)smap.ptr, smap.pitch, src_res->format, sr,
                           (UINT8 *)dmap.ptr, dmap.pitch, dst_res->format, dr,
                           same_sub, mirror_x, mirror_y, src_ckey, ckey, linear);

    if (!same_sub)
        umd_unmap_subres(dev, &smap);
    umd_unmap_subres(dev, &dmap);
    return hr;
}

#ifdef G7_LAB_PS20
static HRESULT umd_blt_depth_2d(G7_DEVICE *dev,
                                G7_RESOURCE *src_res, UINT src_sub, RECT sr,
                                G7_RESOURCE *dst_res, UINT dst_sub, RECT dr,
                                BOOLEAN mirror_x, BOOLEAN mirror_y) {
    if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top)
        return E_INVALIDARG;
    if (dr.left < 0 || dr.top < 0 || dr.right <= dr.left || dr.bottom <= dr.top)
        return E_INVALIDARG;

    G7_SUBRES *ss = &src_res->subs[src_sub];
    G7_SUBRES *ds = &dst_res->subs[dst_sub];
    if ((UINT)sr.right > ss->width || (UINT)sr.bottom > ss->height ||
        (UINT)dr.right > ds->width || (UINT)dr.bottom > ds->height)
        return E_INVALIDARG;

    UINT bpp = umd_depth_bpp(src_res->format);
    if (bpp != 2u && bpp != 4u)
        return D3DDDIERR_NOTAVAILABLE;

    BOOLEAN same_sub = (src_res == dst_res && src_sub == dst_sub) ? TRUE : FALSE;

    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
    if (dev->accel2d_caps || dev->r3d.caps) {
        umd_accel2d_prepare_subres(dev, dst_res, dst_sub);
        if (!same_sub)
            umd_accel2d_prepare_subres(dev, src_res, src_sub);
    }

    G7_MAPPED_SUBRES smap, dmap;
    HRESULT hr = umd_map_subres_ex(dev, dst_res, dst_sub, FALSE,
                                   same_sub ? FALSE : TRUE, FALSE, &dmap);
    if (FAILED(hr))
        return hr;

    if (same_sub) {
        smap = dmap;
        smap.km_locked = FALSE;
    } else {
        hr = umd_map_subres_ex(dev, src_res, src_sub, TRUE, FALSE, FALSE, &smap);
        if (FAILED(hr)) {
            umd_unmap_subres(dev, &dmap);
            return hr;
        }
    }

    UINT sw = (UINT)(sr.right - sr.left);
    UINT sh = (UINT)(sr.bottom - sr.top);
    UINT dw = (UINT)(dr.right - dr.left);
    UINT dh = (UINT)(dr.bottom - dr.top);

    if (sw == dw && sh == dh && !mirror_x && !mirror_y) {
        BOOLEAN reverse_y = (same_sub && dr.top > sr.top) ? TRUE : FALSE;
        SIZE_T row_bytes = (SIZE_T)dw * (SIZE_T)bpp;
        for (UINT line = 0u; line < dh; line++) {
            UINT y = reverse_y ? (dh - 1u - line) : line;
            const UINT8 *src_row =
                (const UINT8 *)smap.ptr +
                (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)smap.pitch +
                (SIZE_T)sr.left * (SIZE_T)bpp;
            UINT8 *dst_row =
                (UINT8 *)dmap.ptr +
                (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dmap.pitch +
                (SIZE_T)dr.left * (SIZE_T)bpp;
            umd_move(dst_row, src_row, row_bytes);
        }
        if (!same_sub)
            umd_unmap_subres(dev, &smap);
        umd_unmap_subres(dev, &dmap);
        return S_OK;
    }

    UINT8 *scratch = NULL;
    const UINT8 *src_base = (const UINT8 *)smap.ptr;
    UINT src_pitch = smap.pitch;
    LONG src_ox = sr.left;
    LONG src_oy = sr.top;

    if (same_sub) {
        SIZE_T scratch_bytes = (SIZE_T)sw * (SIZE_T)sh * (SIZE_T)bpp;
        scratch = (UINT8 *)umd_alloc(scratch_bytes);
        if (!scratch) {
            umd_unmap_subres(dev, &dmap);
            return E_OUTOFMEMORY;
        }
        for (UINT y = 0u; y < sh; y++) {
            const UINT8 *src_row =
                (const UINT8 *)smap.ptr +
                (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)smap.pitch +
                (SIZE_T)sr.left * (SIZE_T)bpp;
            umd_copy(scratch + (SIZE_T)y * (SIZE_T)sw * (SIZE_T)bpp,
                     src_row, (SIZE_T)sw * (SIZE_T)bpp);
        }
        src_base = scratch;
        src_pitch = sw * bpp;
        src_ox = 0;
        src_oy = 0;
    }

    for (UINT y = 0u; y < dh; y++) {
        UINT sy = (UINT)(((UINT64)y * (UINT64)sh) / (UINT64)dh);
        if (mirror_y)
            sy = sh - 1u - sy;
        const UINT8 *src_row =
            src_base + (SIZE_T)(src_oy + (LONG)sy) * (SIZE_T)src_pitch +
            (SIZE_T)src_ox * (SIZE_T)bpp;
        UINT8 *dst_row =
            (UINT8 *)dmap.ptr + (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dmap.pitch +
            (SIZE_T)dr.left * (SIZE_T)bpp;
        if (bpp == 2u) {
            const UINT16 *s16 = (const UINT16 *)src_row;
            UINT16 *d16 = (UINT16 *)dst_row;
            for (UINT x = 0u; x < dw; x++) {
                UINT sx = (UINT)(((UINT64)x * (UINT64)sw) / (UINT64)dw);
                if (mirror_x)
                    sx = sw - 1u - sx;
                d16[x] = s16[sx];
            }
        } else {
            const UINT32 *s32 = (const UINT32 *)src_row;
            UINT32 *d32 = (UINT32 *)dst_row;
            for (UINT x = 0u; x < dw; x++) {
                UINT sx = (UINT)(((UINT64)x * (UINT64)sw) / (UINT64)dw);
                if (mirror_x)
                    sx = sw - 1u - sx;
                d32[x] = s32[sx];
            }
        }
    }

    if (scratch)
        umd_free(scratch);
    if (!same_sub)
        umd_unmap_subres(dev, &smap);
    umd_unmap_subres(dev, &dmap);
    return S_OK;
}

static HRESULT umd_blt_raw_2d(G7_DEVICE *dev,
                              G7_RESOURCE *src_res, UINT src_sub, RECT sr,
                              G7_RESOURCE *dst_res, UINT dst_sub, RECT dr) {
    if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top)
        return E_INVALIDARG;
    if (dr.left < 0 || dr.top < 0 || dr.right <= dr.left || dr.bottom <= dr.top)
        return E_INVALIDARG;
    if (src_res->format != dst_res->format || !umd_is_fl91_tex_format(src_res->format))
        return D3DDDIERR_NOTAVAILABLE;

    G7_SUBRES *ss = &src_res->subs[src_sub];
    G7_SUBRES *ds = &dst_res->subs[dst_sub];
    if ((UINT)sr.right > ss->width || (UINT)sr.bottom > ss->height ||
        (UINT)dr.right > ds->width || (UINT)dr.bottom > ds->height)
        return E_INVALIDARG;

    UINT sw = (UINT)(sr.right - sr.left);
    UINT sh = (UINT)(sr.bottom - sr.top);
    UINT dw = (UINT)(dr.right - dr.left);
    UINT dh = (UINT)(dr.bottom - dr.top);
    if (sw != dw || sh != dh)
        return D3DDDIERR_NOTAVAILABLE;

    BOOLEAN is_dxt = umd_is_dxt_format(src_res->format);
    if (is_dxt) {
        if (((UINT)sr.left & 3u) != 0u || ((UINT)sr.top & 3u) != 0u ||
            ((UINT)dr.left & 3u) != 0u || ((UINT)dr.top & 3u) != 0u)
            return E_INVALIDARG;
        if ((sw & 3u) != 0u && ((UINT)sr.right != ss->width || (UINT)dr.right != ds->width))
            return E_INVALIDARG;
        if ((sh & 3u) != 0u && ((UINT)sr.bottom != ss->height || (UINT)dr.bottom != ds->height))
            return E_INVALIDARG;
    }

    BOOLEAN same_sub = (src_res == dst_res && src_sub == dst_sub) ? TRUE : FALSE;

    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
    if (dev->accel2d_caps || dev->r3d.caps) {
        umd_accel2d_prepare_subres(dev, dst_res, dst_sub);
        if (!same_sub)
            umd_accel2d_prepare_subres(dev, src_res, src_sub);
    }

    G7_MAPPED_SUBRES smap, dmap;
    HRESULT hr = umd_map_subres_ex(dev, dst_res, dst_sub, FALSE,
                                   same_sub ? FALSE : TRUE, FALSE, &dmap);
    if (FAILED(hr))
        return hr;

    if (same_sub) {
        smap = dmap;
        smap.km_locked = FALSE;
    } else {
        hr = umd_map_subres_ex(dev, src_res, src_sub, TRUE, FALSE, FALSE, &smap);
        if (FAILED(hr)) {
            umd_unmap_subres(dev, &dmap);
            return hr;
        }
    }

    if (is_dxt) {
        UINT block_bytes = umd_format_block_bytes(src_res->format);
        UINT src_bx = (UINT)sr.left / 4u;
        UINT src_by = (UINT)sr.top / 4u;
        UINT dst_bx = (UINT)dr.left / 4u;
        UINT dst_by = (UINT)dr.top / 4u;
        UINT w_blocks = (sw + 3u) / 4u;
        UINT h_blocks = (sh + 3u) / 4u;
        SIZE_T row_bytes = (SIZE_T)w_blocks * (SIZE_T)block_bytes;
        BOOLEAN reverse_y = (same_sub && dst_by > src_by) ? TRUE : FALSE;
        for (UINT line = 0u; line < h_blocks; line++) {
            UINT by = reverse_y ? (h_blocks - 1u - line) : line;
            const UINT8 *src_row = (const UINT8 *)smap.ptr +
                                   (SIZE_T)(src_by + by) * (SIZE_T)smap.pitch +
                                   (SIZE_T)src_bx * (SIZE_T)block_bytes;
            UINT8 *dst_row = (UINT8 *)dmap.ptr +
                             (SIZE_T)(dst_by + by) * (SIZE_T)dmap.pitch +
                             (SIZE_T)dst_bx * (SIZE_T)block_bytes;
            umd_move(dst_row, src_row, row_bytes);
        }
    } else {
        UINT bpp = umd_format_texel_bytes(src_res->format);
        if (bpp == 0u) {
            if (!same_sub)
                umd_unmap_subres(dev, &smap);
            umd_unmap_subres(dev, &dmap);
            return D3DDDIERR_NOTAVAILABLE;
        }
        SIZE_T row_bytes = (SIZE_T)dw * (SIZE_T)bpp;
        BOOLEAN reverse_y = (same_sub && dr.top > sr.top) ? TRUE : FALSE;
        for (UINT line = 0u; line < dh; line++) {
            UINT y = reverse_y ? (dh - 1u - line) : line;
            const UINT8 *src_row = (const UINT8 *)smap.ptr +
                                   (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)smap.pitch +
                                   (SIZE_T)sr.left * (SIZE_T)bpp;
            UINT8 *dst_row = (UINT8 *)dmap.ptr +
                             (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dmap.pitch +
                             (SIZE_T)dr.left * (SIZE_T)bpp;
            umd_move(dst_row, src_row, row_bytes);
        }
    }

    if (!same_sub)
        umd_unmap_subres(dev, &smap);
    umd_unmap_subres(dev, &dmap);
    return S_OK;
}
#endif

#ifdef G7_LAB_PS20
static HRESULT umd_blt_km(G7_DEVICE *dev,
                          G7_RESOURCE *src, UINT src_sub_idx, RECT sr,
                          G7_RESOURCE *dst, UINT dst_sub_idx, RECT dr,
                          BOOLEAN mirror_x, BOOLEAN mirror_y,
                          BOOLEAN src_ckey, UINT32 ckey,
                          BOOLEAN linear,
                          BOOLEAN present_to_dwm,
                          BOOLEAN end_present_to_dwm) {
    G7_SUBRES *src_sub = &src->subs[src_sub_idx];
    G7_SUBRES *dst_sub = &dst->subs[dst_sub_idx];

    if (src_sub->app_locked || dst_sub->app_locked)
        return D3DDDIERR_CANTRENDERLOCKEDALLOCATION;

    if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top)
        return E_INVALIDARG;
    if (dr.left < 0 || dr.top < 0 || dr.right <= dr.left || dr.bottom <= dr.top)
        return E_INVALIDARG;
    if ((UINT)sr.right > src_sub->width || (UINT)sr.bottom > src_sub->height ||
        (UINT)dr.right > dst_sub->width || (UINT)dr.bottom > dst_sub->height)
        return E_INVALIDARG;

    UINT sw = (UINT)(sr.right - sr.left);
    UINT sh = (UINT)(sr.bottom - sr.top);
    UINT dw = (UINT)(dr.right - dr.left);
    UINT dh = (UINT)(dr.bottom - dr.top);
    UINT force_opaque = (src->format == D3DDDIFMT_X8R8G8B8 ||
                         dst->format == D3DDDIFMT_X8R8G8B8)
                            ? 1u
                            : 0u;

    /* Fast 1:1 direct KM path: routes via pfnRenderCb -> G7Render without pfnLockCb. */
    if (sw == dw && sh == dh && !mirror_x && !mirror_y && !src_ckey &&
        src_sub->has_km_alloc && dst_sub->has_km_alloc) {
        G7_RENDER_BLT_RECT r;
        r.src_x = (INT32)sr.left;
        r.src_y = (INT32)sr.top;
        r.dst_x = (INT32)dr.left;
        r.dst_y = (INT32)dr.top;
        r.width = (UINT32)dw;
        r.height = (UINT32)dh;
        BOOLEAN flush_now = (!present_to_dwm || end_present_to_dwm) ? TRUE : FALSE;
        return umd_submit_km_blt_1to1(dev, src_sub->hAllocation, dst_sub->hAllocation,
                                      force_opaque, &r, flush_now);
    }

    /* Transform / sysmem fallback: stage opened-shared surfaces and PresentToDwm targets
     * through temporary owned KM shadow allocations, avoiding pfnLockCb on opened-shared
     * resources while still submitting PresentToDwm via pfnRenderCb. */
    BOOLEAN stage_src = src->opened_shared ? TRUE : FALSE;
    BOOLEAN stage_dst = (dst->opened_shared || (present_to_dwm && dst_sub->has_km_alloc))
                            ? TRUE
                            : FALSE;

    if (!stage_src && !stage_dst) {
        return umd_blt_2d(dev, src, src_sub_idx, sr, dst, dst_sub_idx, dr,
                          mirror_x, mirror_y, src_ckey, ckey, linear);
    }

    if (stage_src && !src_sub->has_km_alloc)
        return D3DDDIERR_INVALIDCALL;
    if (stage_dst && !dst_sub->has_km_alloc)
        return D3DDDIERR_INVALIDCALL;

    if (dev->r3d.op_count > 0u) {
        HRESULT hr3 = umd_r3d_flush_batch(dev);
        if (FAILED(hr3))
            return hr3;
    }
    if (dev->pending_blts.rect_count > 0u) {
        HRESULT flush_hr = umd_flush_pending_blts(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }

    HRESULT hr = S_OK;
    G7_TEMP_KM_SURF tmp_src;
    G7_TEMP_KM_SURF tmp_dst;
    umd_zero(&tmp_src, sizeof(tmp_src));
    umd_zero(&tmp_dst, sizeof(tmp_dst));

    G7_MAPPED_SUBRES smap;
    G7_MAPPED_SUBRES dmap;
    umd_zero(&smap, sizeof(smap));
    umd_zero(&dmap, sizeof(dmap));
    VOID *tmp_src_ptr = NULL;
    VOID *tmp_dst_ptr = NULL;

    const UINT8 *cpu_src_ptr = NULL;
    UINT cpu_src_pitch = 0u;
    RECT cpu_sr = sr;

    UINT8 *cpu_dst_ptr = NULL;
    UINT cpu_dst_pitch = 0u;
    RECT cpu_dr = dr;

    if (stage_src) {
        hr = umd_alloc_temp_km_surf(dev, sw, sh, &tmp_src);
        if (FAILED(hr))
            goto cleanup;
        G7_RENDER_BLT_RECT r;
        r.src_x = (INT32)sr.left;
        r.src_y = (INT32)sr.top;
        r.dst_x = 0;
        r.dst_y = 0;
        r.width = (UINT32)sw;
        r.height = (UINT32)sh;
        hr = umd_submit_km_blt_1to1(dev, src_sub->hAllocation, tmp_src.hAllocation,
                                    (src->format == D3DDDIFMT_X8R8G8B8) ? 1u : 0u,
                                    &r, TRUE);
        if (FAILED(hr))
            goto cleanup;
    }

    if (stage_dst) {
        hr = umd_alloc_temp_km_surf(dev, dw, dh, &tmp_dst);
        if (FAILED(hr))
            goto cleanup;
        if (src_ckey) {
            G7_RENDER_BLT_RECT r;
            r.src_x = (INT32)dr.left;
            r.src_y = (INT32)dr.top;
            r.dst_x = 0;
            r.dst_y = 0;
            r.width = (UINT32)dw;
            r.height = (UINT32)dh;
            hr = umd_submit_km_blt_1to1(dev, dst_sub->hAllocation, tmp_dst.hAllocation,
                                        0u, &r, TRUE);
            if (FAILED(hr))
                goto cleanup;
        }
    }

    hr = umd_flush_gpu(dev);
    if (FAILED(hr))
        goto cleanup;
    if (dev->accel2d_caps || dev->r3d.caps) {
        if (stage_src)
            umd_accel2d_prepare_km_handle(dev, tmp_src.hAllocation);
        else
            umd_accel2d_prepare_subres(dev, src, src_sub_idx);
        if (stage_dst)
            umd_accel2d_prepare_km_handle(dev, tmp_dst.hAllocation);
        else
            umd_accel2d_prepare_subres(dev, dst, dst_sub_idx);
    }

    if (stage_src) {
        hr = umd_lock_km_alloc(dev, tmp_src.hAllocation, TRUE, FALSE, FALSE, &tmp_src_ptr);
        if (FAILED(hr))
            goto cleanup;
        cpu_src_ptr = (const UINT8 *)tmp_src_ptr;
        cpu_src_pitch = tmp_src.pitch;
        cpu_sr.left = 0;
        cpu_sr.top = 0;
        cpu_sr.right = (LONG)sw;
        cpu_sr.bottom = (LONG)sh;
    } else {
        hr = umd_map_subres_ex(dev, src, src_sub_idx, TRUE, FALSE, FALSE, &smap);
        if (FAILED(hr))
            goto cleanup;
        cpu_src_ptr = (const UINT8 *)smap.ptr;
        cpu_src_pitch = smap.pitch;
    }

    if (stage_dst) {
        hr = umd_lock_km_alloc(dev, tmp_dst.hAllocation, FALSE,
                               src_ckey ? FALSE : TRUE, FALSE, &tmp_dst_ptr);
        if (FAILED(hr))
            goto cleanup;
        cpu_dst_ptr = (UINT8 *)tmp_dst_ptr;
        cpu_dst_pitch = tmp_dst.pitch;
        cpu_dr.left = 0;
        cpu_dr.top = 0;
        cpu_dr.right = (LONG)dw;
        cpu_dr.bottom = (LONG)dh;
    } else {
        hr = umd_map_subres_ex(dev, dst, dst_sub_idx, FALSE,
                               src_ckey ? FALSE : TRUE, FALSE, &dmap);
        if (FAILED(hr))
            goto cleanup;
        cpu_dst_ptr = (UINT8 *)dmap.ptr;
        cpu_dst_pitch = dmap.pitch;
    }

    hr = umd_blt_2d_mapped(cpu_src_ptr, cpu_src_pitch, src->format, cpu_sr,
                           cpu_dst_ptr, cpu_dst_pitch, dst->format, cpu_dr,
                           FALSE, mirror_x, mirror_y, src_ckey, ckey, linear);

    /* Unlock read-only source BEFORE writable destination so mark_cpu_dirty
     * escapes never execute while another pfnLockCb mapping is still held. */
    if (tmp_src_ptr) {
        umd_unlock_km_alloc(dev, tmp_src.hAllocation, FALSE);
        tmp_src_ptr = NULL;
    }
    if (smap.km_locked)
        umd_unmap_subres(dev, &smap);
    if (tmp_dst_ptr) {
        umd_unlock_km_alloc(dev, tmp_dst.hAllocation, TRUE);
        tmp_dst_ptr = NULL;
    }
    if (dmap.km_locked)
        umd_unmap_subres(dev, &dmap);

    if (SUCCEEDED(hr) && stage_dst) {
        G7_RENDER_BLT_RECT r;
        r.src_x = 0;
        r.src_y = 0;
        r.dst_x = (INT32)dr.left;
        r.dst_y = (INT32)dr.top;
        r.width = (UINT32)dw;
        r.height = (UINT32)dh;
        hr = umd_submit_km_blt_1to1(dev, tmp_dst.hAllocation, dst_sub->hAllocation,
                                    force_opaque, &r, TRUE);
    }

cleanup:
    if (tmp_src_ptr)
        umd_unlock_km_alloc(dev, tmp_src.hAllocation, FALSE);
    if (smap.km_locked)
        umd_unmap_subres(dev, &smap);
    if (tmp_dst_ptr)
        umd_unlock_km_alloc(dev, tmp_dst.hAllocation, TRUE);
    if (dmap.km_locked)
        umd_unmap_subres(dev, &dmap);
    if (tmp_dst.hAllocation)
        umd_free_temp_km_surf(dev, &tmp_dst);
    if (tmp_src.hAllocation)
        umd_free_temp_km_surf(dev, &tmp_src);
    return hr;
}
#endif

static HRESULT APIENTRY G7UmdBlt(HANDLE hDevice, CONST D3DDDIARG_BLT *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    if (pData->Flags.Rotate || pData->Flags.LinearToSrgb || pData->Flags.DstColorKey)
        return D3DDDIERR_NOTAVAILABLE;

    G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
    G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
    if (!src || !dst || src->is_linear_buffer || dst->is_linear_buffer ||
#ifdef G7_LAB_PS20
        src->is_volume || dst->is_volume ||
#endif
        pData->SrcSubResourceIndex >= src->surf_count ||
        pData->DstSubResourceIndex >= dst->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

#ifdef G7_LAB_PS20
    BOOLEAN linear = (pData->Flags.Linear && !pData->Flags.Point) ? TRUE : FALSE;
    BOOLEAN present_to_dwm = (pData->Flags.BeginPresentToDwm ||
                              pData->Flags.ContinuePresentToDwm ||
                              pData->Flags.EndPresentToDwm)
                                 ? TRUE
                                 : FALSE;
    {
        G7_SUBRES *src_sub = &src->subs[pData->SrcSubResourceIndex];
        G7_SUBRES *dst_sub = &dst->subs[pData->DstSubResourceIndex];
        if ((dev->accel2d_caps & G7_2D_CAP_BLT) != 0u &&
            !src->is_depth_stencil && !dst->is_depth_stencil &&
            !src->is_cubemap && !dst->is_cubemap &&
            !src->is_volume && !dst->is_volume &&
            umd_is_color32_format(src->format) && umd_is_color32_format(dst->format) &&
            src_sub->has_km_alloc && dst_sub->has_km_alloc &&
            !src_sub->app_locked && !dst_sub->app_locked &&
            !pData->Flags.SrcColorKey) {
            /* Let DWM multi-window blts coalesce cleanly into 1-2 batches per frame;
             * only flush immediately on EndPresentToDwm or direct primary writes. */
            BOOLEAN flush_now = present_to_dwm
                                    ? (pData->Flags.EndPresentToDwm ? TRUE : FALSE)
                                    : (dst->flags.Primary ? TRUE : FALSE);
            HRESULT hr2d = umd_accel2d_emit_stretch(
                dev, src, pData->SrcSubResourceIndex,
                dst, pData->DstSubResourceIndex,
                pData->SrcRect, pData->DstRect,
                linear,
                pData->Flags.MirrorLeftRight ? TRUE : FALSE,
                pData->Flags.MirrorUpDown ? TRUE : FALSE,
                flush_now);
            if (SUCCEEDED(hr2d) || hr2d == E_INVALIDARG)
                return hr2d;
        }
    }
    BOOLEAN needs_km_blt = (present_to_dwm || src->opened_shared || dst->opened_shared)
                               ? TRUE
                               : FALSE;
    if (needs_km_blt) {
        if (src->is_depth_stencil || dst->is_depth_stencil ||
            !umd_is_color32_format(src->format) || !umd_is_color32_format(dst->format))
            return D3DDDIERR_NOTAVAILABLE;
        if (linear && pData->Flags.SrcColorKey)
            return D3DDDIERR_NOTAVAILABLE;
        return umd_blt_km(dev,
                          src, pData->SrcSubResourceIndex, pData->SrcRect,
                          dst, pData->DstSubResourceIndex, pData->DstRect,
                          pData->Flags.MirrorLeftRight ? TRUE : FALSE,
                          pData->Flags.MirrorUpDown ? TRUE : FALSE,
                          pData->Flags.SrcColorKey ? TRUE : FALSE,
                          pData->ColorKey,
                          linear,
                          present_to_dwm,
                          pData->Flags.EndPresentToDwm ? TRUE : FALSE);
    }
    if (src->is_depth_stencil != dst->is_depth_stencil)
        return D3DDDIERR_NOTAVAILABLE;
    if (src->is_depth_stencil) {
        if (src->format != dst->format || pData->Flags.SrcColorKey || linear)
            return D3DDDIERR_NOTAVAILABLE;
        return umd_blt_depth_2d(dev,
                                src, pData->SrcSubResourceIndex, pData->SrcRect,
                                dst, pData->DstSubResourceIndex, pData->DstRect,
                                pData->Flags.MirrorLeftRight ? TRUE : FALSE,
                                pData->Flags.MirrorUpDown ? TRUE : FALSE);
    }
    if (!umd_is_color32_format(src->format) || !umd_is_color32_format(dst->format)) {
        if (src->format != dst->format || !umd_is_fl91_tex_format(src->format))
            return D3DDDIERR_NOTAVAILABLE;
        if (pData->Flags.SrcColorKey || pData->Flags.MirrorLeftRight ||
            pData->Flags.MirrorUpDown)
            return D3DDDIERR_NOTAVAILABLE;
        return umd_blt_raw_2d(dev,
                              src, pData->SrcSubResourceIndex, pData->SrcRect,
                              dst, pData->DstSubResourceIndex, pData->DstRect);
    }
    if (linear && pData->Flags.SrcColorKey)
        return D3DDDIERR_NOTAVAILABLE;
#else
    BOOLEAN linear = FALSE;
#endif

    return umd_blt_2d(dev,
                      src, pData->SrcSubResourceIndex, pData->SrcRect,
                      dst, pData->DstSubResourceIndex, pData->DstRect,
                      pData->Flags.MirrorLeftRight ? TRUE : FALSE,
                      pData->Flags.MirrorUpDown ? TRUE : FALSE,
                      pData->Flags.SrcColorKey ? TRUE : FALSE,
                      pData->ColorKey,
                      linear);
}

static HRESULT APIENTRY G7UmdTexBlt(HANDLE hDevice, CONST D3DDDIARG_TEXBLT *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
#ifndef G7_LAB_PS20
    if (pData->CubeMapFace != 0u)
        return D3DDDIERR_NOTAVAILABLE;
#endif

    G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
    G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
    if (!src || !dst || src->is_linear_buffer || dst->is_linear_buffer ||
#ifdef G7_LAB_PS20
        src->is_volume || dst->is_volume ||
#endif
        src->is_depth_stencil || dst->is_depth_stencil)
        return D3DDDIERR_INVALIDHANDLE;

#ifdef G7_LAB_PS20
    if (!src->is_cubemap && !dst->is_cubemap) {
        if (pData->CubeMapFace != 0u)
            return D3DDDIERR_NOTAVAILABLE;
    } else {
        if (pData->CubeMapFace >= 6u)
            return E_INVALIDARG;
    }
    UINT src_mips = src->is_cubemap ? (src->surf_count / 6u) : src->surf_count;
    UINT dst_mips = dst->is_cubemap ? (dst->surf_count / 6u) : dst->surf_count;
    UINT src_base = src->is_cubemap ? (pData->CubeMapFace * src_mips) : 0u;
    UINT dst_base = dst->is_cubemap ? (pData->CubeMapFace * dst_mips) : 0u;
    if (src_mips == 0u || dst_mips == 0u ||
        src_base >= src->surf_count || dst_base >= dst->surf_count)
        return D3DDDIERR_INVALIDCALL;

    BOOLEAN use_color32 = (umd_is_color32_format(src->format) &&
                           umd_is_color32_format(dst->format))
                              ? TRUE
                              : FALSE;
    if (!use_color32 && (src->format != dst->format || !umd_is_fl91_tex_format(src->format)))
        return D3DDDIERR_NOTAVAILABLE;
#else
    UINT src_mips = src->surf_count;
    UINT dst_mips = dst->surf_count;
    UINT src_base = 0u;
    UINT dst_base = 0u;
#endif

    if (pData->SrcRect.left < 0 || pData->SrcRect.top < 0 ||
        pData->SrcRect.right <= pData->SrcRect.left ||
        pData->SrcRect.bottom <= pData->SrcRect.top ||
        pData->DstPoint.x < 0 || pData->DstPoint.y < 0)
        return E_INVALIDARG;

    UINT cw = (UINT)(pData->SrcRect.right - pData->SrcRect.left);
    UINT ch = (UINT)(pData->SrcRect.bottom - pData->SrcRect.top);
    if ((UINT)pData->DstPoint.x > dst->subs[dst_base].width ||
        cw > dst->subs[dst_base].width - (UINT)pData->DstPoint.x ||
        (UINT)pData->DstPoint.y > dst->subs[dst_base].height ||
        ch > dst->subs[dst_base].height - (UINT)pData->DstPoint.y)
        return E_INVALIDARG;

    RECT dr = {
        pData->DstPoint.x,
        pData->DstPoint.y,
        pData->DstPoint.x + (LONG)cw,
        pData->DstPoint.y + (LONG)ch,
    };
#ifdef G7_LAB_PS20
    HRESULT hr = use_color32
                     ? umd_blt_2d(dev, src, src_base, pData->SrcRect, dst, dst_base, dr,
                                  FALSE, FALSE, FALSE, 0u, FALSE)
                     : umd_blt_raw_2d(dev, src, src_base, pData->SrcRect, dst, dst_base, dr);
    if (SUCCEEDED(hr))
        dst->r3d_cpu_ver++;
#else
    HRESULT hr = umd_blt_2d(dev, src, src_base, pData->SrcRect, dst, dst_base, dr,
                            FALSE, FALSE, FALSE, 0u, FALSE);
#endif
    if (FAILED(hr) || src_mips <= 1u || dst_mips <= 1u)
        return hr;

    /* Per WDDM TexBlt semantics, propagate matching lower mip levels when both
     * textures carry sublevels of identical top-level dimensions. */
    if (src->subs[src_base].width != dst->subs[dst_base].width ||
        src->subs[src_base].height != dst->subs[dst_base].height)
        return hr;

    UINT levels = (src_mips < dst_mips) ? src_mips : dst_mips;
#ifdef G7_LAB_PS20
    BOOLEAN is_dxt = umd_is_dxt_format(src->format);
#endif
    for (UINT k = 1u; k < levels && k < 31u; k++) {
        UINT s_idx = src_base + k;
        UINT d_idx = dst_base + k;
        if (src->subs[s_idx].width != dst->subs[d_idx].width ||
            src->subs[s_idx].height != dst->subs[d_idx].height)
            break;
        UINT max_w = src->subs[s_idx].width;
        UINT max_h = src->subs[s_idx].height;
        UINT sr_l = (UINT)pData->SrcRect.left >> k;
        UINT sr_t = (UINT)pData->SrcRect.top >> k;
        UINT sr_r = ((UINT)pData->SrcRect.right + ((1u << k) - 1u)) >> k;
        UINT sr_b = ((UINT)pData->SrcRect.bottom + ((1u << k) - 1u)) >> k;
        if (sr_l >= max_w) sr_l = max_w - 1u;
        if (sr_t >= max_h) sr_t = max_h - 1u;
        if (sr_r > max_w) sr_r = max_w;
        if (sr_b > max_h) sr_b = max_h;
        if (sr_r <= sr_l) sr_r = sr_l + 1u;
        if (sr_b <= sr_t) sr_b = sr_t + 1u;

        UINT dx = (UINT)pData->DstPoint.x >> k;
        UINT dy = (UINT)pData->DstPoint.y >> k;
        if (dx >= max_w) dx = max_w - 1u;
        if (dy >= max_h) dy = max_h - 1u;

#ifdef G7_LAB_PS20
        if (is_dxt) {
            sr_l &= ~3u;
            sr_t &= ~3u;
            sr_r = (sr_r + 3u) & ~3u;
            sr_b = (sr_b + 3u) & ~3u;
            if (sr_r > max_w) sr_r = max_w;
            if (sr_b > max_h) sr_b = max_h;
            dx &= ~3u;
            dy &= ~3u;
        }
#endif

        UINT dw_k = sr_r - sr_l;
        UINT dh_k = sr_b - sr_t;
        if (dx + dw_k > max_w) {
            dw_k = max_w - dx;
#ifdef G7_LAB_PS20
            if (is_dxt && (dw_k & 3u) != 0u && sr_l + dw_k != max_w)
                dw_k &= ~3u;
#endif
            sr_r = sr_l + dw_k;
        }
        if (dy + dh_k > max_h) {
            dh_k = max_h - dy;
#ifdef G7_LAB_PS20
            if (is_dxt && (dh_k & 3u) != 0u && sr_t + dh_k != max_h)
                dh_k &= ~3u;
#endif
            sr_b = sr_t + dh_k;
        }
        if (dw_k == 0u || dh_k == 0u)
            continue;

        RECT sr_k = { (LONG)sr_l, (LONG)sr_t, (LONG)sr_r, (LONG)sr_b };
        RECT dr_k = { (LONG)dx, (LONG)dy, (LONG)(dx + dw_k), (LONG)(dy + dh_k) };
#ifdef G7_LAB_PS20
        hr = use_color32
                 ? umd_blt_2d(dev, src, s_idx, sr_k, dst, d_idx, dr_k,
                              FALSE, FALSE, FALSE, 0u, FALSE)
                 : umd_blt_raw_2d(dev, src, s_idx, sr_k, dst, d_idx, dr_k);
#else
        hr = umd_blt_2d(dev, src, s_idx, sr_k, dst, d_idx, dr_k, FALSE, FALSE, FALSE, 0u, FALSE);
#endif
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

#ifdef G7_LAB_PS20
static HRESULT umd_volblt_sub(G7_DEVICE *dev,
                              G7_RESOURCE *src, UINT src_sub, D3DDDIBOX box,
                              G7_RESOURCE *dst, UINT dst_sub,
                              UINT dst_x, UINT dst_y, UINT dst_z) {
    if (src_sub >= src->surf_count || dst_sub >= dst->surf_count)
        return D3DDDIERR_INVALIDCALL;

    G7_SUBRES *ss = &src->subs[src_sub];
    G7_SUBRES *ds = &dst->subs[dst_sub];
    UINT src_d = ss->depth ? ss->depth : 1u;
    UINT dst_d = ds->depth ? ds->depth : 1u;

    if (box.Left >= box.Right || box.Right > ss->width ||
        box.Top >= box.Bottom || box.Bottom > ss->height ||
        box.Front >= box.Back || box.Back > src_d)
        return E_INVALIDARG;

    UINT bw = box.Right - box.Left;
    UINT bh = box.Bottom - box.Top;
    UINT bd = box.Back - box.Front;
    if (dst_x > ds->width || bw > ds->width - dst_x ||
        dst_y > ds->height || bh > ds->height - dst_y ||
        dst_z > dst_d || bd > dst_d - dst_z)
        return E_INVALIDARG;

    UINT bpp = umd_format_texel_bytes(src->format);
    if (bpp == 0u)
        return D3DDDIERR_NOTAVAILABLE;

    BOOLEAN same_sub = (src == dst && src_sub == dst_sub) ? TRUE : FALSE;

    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
    if (dev->accel2d_caps || dev->r3d.caps) {
        umd_accel2d_prepare_subres(dev, dst, dst_sub);
        if (!same_sub)
            umd_accel2d_prepare_subres(dev, src, src_sub);
    }

    G7_MAPPED_SUBRES smap, dmap;
    HRESULT hr = umd_map_subres_ex(dev, dst, dst_sub, FALSE,
                                   same_sub ? FALSE : TRUE, FALSE, &dmap);
    if (FAILED(hr))
        return hr;

    if (same_sub) {
        smap = dmap;
        smap.km_locked = FALSE;
    } else {
        hr = umd_map_subres_ex(dev, src, src_sub, TRUE, FALSE, FALSE, &smap);
        if (FAILED(hr)) {
            umd_unmap_subres(dev, &dmap);
            return hr;
        }
    }

    BOOLEAN reverse_z = (same_sub && dst_z > box.Front) ? TRUE : FALSE;
    BOOLEAN reverse_y = (same_sub && dst_z == box.Front && dst_y > box.Top) ? TRUE : FALSE;
    SIZE_T row_bytes = (SIZE_T)bw * (SIZE_T)bpp;

    for (UINT iz = 0u; iz < bd; iz++) {
        UINT z = reverse_z ? (bd - 1u - iz) : iz;
        const UINT8 *src_slice = (const UINT8 *)smap.ptr +
                                 (SIZE_T)(box.Front + z) * (SIZE_T)smap.slice_pitch;
        UINT8 *dst_slice = (UINT8 *)dmap.ptr +
                           (SIZE_T)(dst_z + z) * (SIZE_T)dmap.slice_pitch;
        for (UINT iy = 0u; iy < bh; iy++) {
            UINT y = reverse_y ? (bh - 1u - iy) : iy;
            const UINT8 *src_row = src_slice +
                                   (SIZE_T)(box.Top + y) * (SIZE_T)smap.pitch +
                                   (SIZE_T)box.Left * (SIZE_T)bpp;
            UINT8 *dst_row = dst_slice +
                             (SIZE_T)(dst_y + y) * (SIZE_T)dmap.pitch +
                             (SIZE_T)dst_x * (SIZE_T)bpp;
            umd_move(dst_row, src_row, row_bytes);
        }
    }

    if (!same_sub)
        umd_unmap_subres(dev, &smap);
    umd_unmap_subres(dev, &dmap);
    return S_OK;
}

static HRESULT APIENTRY G7UmdVolBlt(HANDLE hDevice, CONST D3DDDIARG_VOLUMEBLT *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
    G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
    if (!src || !dst || !src->is_volume || !dst->is_volume)
        return D3DDDIERR_INVALIDHANDLE;
    if (src->format != dst->format || !umd_format_supports_volume(src->format))
        return D3DDDIERR_NOTAVAILABLE;

    HRESULT hr = umd_volblt_sub(dev, src, 0u, pData->SrcBox, dst, 0u,
                                pData->DstX, pData->DstY, pData->DstZ);
    if (FAILED(hr) || src->surf_count <= 1u || dst->surf_count <= 1u)
        return hr;

    UINT s0_d = src->subs[0].depth ? src->subs[0].depth : 1u;
    UINT d0_d = dst->subs[0].depth ? dst->subs[0].depth : 1u;
    if (src->subs[0].width != dst->subs[0].width ||
        src->subs[0].height != dst->subs[0].height ||
        s0_d != d0_d)
        return hr;

    UINT levels = (src->surf_count < dst->surf_count) ? src->surf_count : dst->surf_count;
    for (UINT k = 1u; k < levels && k < 31u; k++) {
        UINT sk_d = src->subs[k].depth ? src->subs[k].depth : 1u;
        UINT dk_d = dst->subs[k].depth ? dst->subs[k].depth : 1u;
        if (src->subs[k].width != dst->subs[k].width ||
            src->subs[k].height != dst->subs[k].height ||
            sk_d != dk_d)
            break;

        UINT max_w = src->subs[k].width;
        UINT max_h = src->subs[k].height;
        UINT max_d = sk_d;

        D3DDDIBOX bk;
        bk.Left = pData->SrcBox.Left >> k;
        bk.Top = pData->SrcBox.Top >> k;
        bk.Front = pData->SrcBox.Front >> k;
        bk.Right = (pData->SrcBox.Right + ((1u << k) - 1u)) >> k;
        bk.Bottom = (pData->SrcBox.Bottom + ((1u << k) - 1u)) >> k;
        bk.Back = (pData->SrcBox.Back + ((1u << k) - 1u)) >> k;

        if (bk.Left >= max_w) bk.Left = max_w - 1u;
        if (bk.Top >= max_h) bk.Top = max_h - 1u;
        if (bk.Front >= max_d) bk.Front = max_d - 1u;
        if (bk.Right > max_w) bk.Right = max_w;
        if (bk.Bottom > max_h) bk.Bottom = max_h;
        if (bk.Back > max_d) bk.Back = max_d;
        if (bk.Right <= bk.Left) bk.Right = bk.Left + 1u;
        if (bk.Bottom <= bk.Top) bk.Bottom = bk.Top + 1u;
        if (bk.Back <= bk.Front) bk.Back = bk.Front + 1u;

        UINT dx = pData->DstX >> k;
        UINT dy = pData->DstY >> k;
        UINT dz = pData->DstZ >> k;
        if (dx >= max_w) dx = max_w - 1u;
        if (dy >= max_h) dy = max_h - 1u;
        if (dz >= max_d) dz = max_d - 1u;

        if (dx + (bk.Right - bk.Left) > max_w)
            bk.Right = bk.Left + (max_w - dx);
        if (dy + (bk.Bottom - bk.Top) > max_h)
            bk.Bottom = bk.Top + (max_h - dy);
        if (dz + (bk.Back - bk.Front) > max_d)
            bk.Back = bk.Front + (max_d - dz);

        hr = umd_volblt_sub(dev, src, k, bk, dst, k, dx, dy, dz);
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}
#endif

static HRESULT APIENTRY G7UmdBufBlt(HANDLE hDevice, CONST D3DDDIARG_BUFFERBLT *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
    G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
    if (!src || !dst || !src->is_linear_buffer || !dst->is_linear_buffer)
        return D3DDDIERR_INVALIDHANDLE;

    G7_SUBRES *ss = &src->subs[0];
    G7_SUBRES *ds = &dst->subs[0];
    if (!ss->sys_ptr || !ds->sys_ptr)
        return D3DDDIERR_INVALIDCALL;
    if (pData->SrcRange.Offset > ss->byte_size ||
        pData->SrcRange.Size > ss->byte_size - pData->SrcRange.Offset ||
        pData->Offset > ds->byte_size ||
        pData->SrcRange.Size > ds->byte_size - pData->Offset)
        return E_INVALIDARG;

    umd_move((UINT8 *)ds->sys_ptr + pData->Offset,
             (const UINT8 *)ss->sys_ptr + pData->SrcRange.Offset,
             pData->SrcRange.Size);
#ifdef G7_LAB_PS20
    dst->r3d_cpu_ver++;
#endif
    return S_OK;
}
