/* Resource allocation, CPU mapping, Clear, ColorFill, Blt, TexBlt, BufBlt, and Present. */

typedef struct {
    VOID   *ptr;
    UINT    pitch;
    UINT    width;
    UINT    height;
    BOOLEAN km_locked;
    D3DKMT_HANDLE hAllocation;
} G7_MAPPED_SUBRES;

static HRESULT umd_map_subres(G7_DEVICE *dev, G7_RESOURCE *res, UINT sub_idx,
                              BOOLEAN read_only, BOOLEAN write_only,
                              G7_MAPPED_SUBRES *out) {
    if (!dev || !res || !out || sub_idx >= res->surf_count)
        return D3DDDIERR_INVALIDCALL;

    G7_SUBRES *sub = &res->subs[sub_idx];
    umd_zero(out, sizeof(*out));
    out->width = sub->width;
    out->height = sub->height;
    out->pitch = sub->pitch;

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
        out->ptr = sub->app_ptr;
        return S_OK;
    }

    D3DDDICB_LOCK lock_cb;
    umd_zero(&lock_cb, sizeof(lock_cb));
    lock_cb.hAllocation = sub->hAllocation;
    lock_cb.Flags.LockEntire = 1u;
    lock_cb.Flags.ReadOnly = read_only ? 1u : 0u;
    lock_cb.Flags.WriteOnly = write_only ? 1u : 0u;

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

    out->ptr = lock_cb.pData;
    out->km_locked = TRUE;
    out->hAllocation = sub->hAllocation;
    return S_OK;
}

static void umd_unmap_subres(G7_DEVICE *dev, G7_MAPPED_SUBRES *map) {
    if (!dev || !map || !map->km_locked)
        return;
    D3DDDICB_UNLOCK unlock_cb;
    unlock_cb.NumAllocations = 1u;
    unlock_cb.phAllocations = &map->hAllocation;
    (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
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
    if (pData->Flags.ZBuffer)
        return D3DDDIERR_NOTAVAILABLE;
#endif
    if (pData->Flags.CubeMap || pData->Flags.Volume ||
        pData->Flags.Overlay || pData->Flags.Video || pData->Flags.CaptureBuffer ||
        pData->Flags.DecodeRenderTarget || pData->Flags.DecodeCompressedBuffer ||
        pData->Flags.VideoProcessRenderTarget || pData->Flags.AutogenMipmap ||
        pData->Flags.DMap || pData->Flags.RestrictedContent)
        return D3DDDIERR_NOTAVAILABLE;

    BOOLEAN is_linear = (pData->Flags.VertexBuffer || pData->Flags.IndexBuffer) ? TRUE : FALSE;
#ifdef G7_LAB_PS20
    BOOLEAN is_depth = (pData->Flags.ZBuffer || umd_is_depth_format(pData->Format)) ? TRUE : FALSE;
    UINT depth_bpp = 0u;
#else
    BOOLEAN is_depth = FALSE;
#endif
    if (is_linear) {
        if (is_depth || pData->Flags.SharedResource || pData->Flags.Primary ||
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
            pData->SurfCount != 1u)
            return D3DDDIERR_NOTAVAILABLE;
        depth_bpp = umd_depth_bpp(pData->Format);
        UINT w = pData->pSurfList[0].Width;
        UINT h = pData->pSurfList[0].Height;
        if (!w || w > G7_KMD_MAX_DIM || !h || h > G7_KMD_MAX_DIM || depth_bpp == 0u)
            return D3DDDIERR_NOTAVAILABLE;
        if ((UINT64)w * (UINT64)depth_bpp * (UINT64)h > (UINT64)G7_KMD_MAX_SURFACE_BYTES)
            return D3DDDIERR_OUTOFVIDEOMEMORY;
#endif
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

    G7_RESOURCE *res = (G7_RESOURCE *)umd_alloc(sizeof(*res));
    if (!res)
        return E_OUTOFMEMORY;

    res->magic = G7_MAGIC_RESOURCE;
    res->hRTResource = pData->hResource;
    res->format = pData->Format;
    res->pool = pData->Pool;
    res->flags = pData->Flags;
    res->mip_levels = pData->MipLevels;
    res->surf_count = pData->SurfCount;
    res->is_linear_buffer = is_linear;
    res->is_depth_stencil = is_depth;

    BOOLEAN need_km = (!is_linear && !is_depth && pData->Pool != D3DDDIPOOL_SYSTEMMEM) ? TRUE : FALSE;

    for (UINT k = 0u; k < pData->SurfCount; k++) {
        const D3DDDI_SURFACEINFO *si = &pData->pSurfList[k];
        G7_SUBRES *sub = &res->subs[k];

        if (is_linear) {
            sub->width = si->Width;
            sub->height = 1u;
            sub->pitch = si->Width;
            sub->byte_size = si->Width;
            if (pData->Pool == D3DDDIPOOL_SYSTEMMEM && si->pSysMem) {
                sub->sys_ptr = (VOID *)(ULONG_PTR)si->pSysMem;
                sub->owns_sys_ptr = FALSE;
            } else {
                sub->sys_ptr = umd_alloc(sub->byte_size);
                if (!sub->sys_ptr) {
                    goto fail_oom;
                }
                sub->owns_sys_ptr = TRUE;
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
                sub->sys_ptr = (VOID *)(ULONG_PTR)si->pSysMem;
                sub->owns_sys_ptr = FALSE;
            } else {
                sub->pitch = min_pitch;
                sub->byte_size = sub->pitch * si->Height;
                sub->sys_ptr = umd_alloc(sub->byte_size);
                if (!sub->sys_ptr)
                    goto fail_oom;
                sub->owns_sys_ptr = TRUE;
            }
            continue;
        }
#endif

        if (!need_km) {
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
            continue;
        }

        /* Video-memory 2D surface: create a real WDDM 1.1 VidMm allocation matching memory.inc. */
        G7_KMD_SURFACE desc;
        umd_zero(&desc, sizeof(desc));
        desc.type = pData->Flags.Primary ? G7_KMD_STDALLOC_SHAREDPRIMARY : G7_KMD_STDALLOC_SHADOW;
        desc.width = si->Width;
        desc.height = si->Height;
        desc.pitch = si->Width * 4u;
        desc.usage = 0u;
        desc.format = pData->Format;
        desc.refresh = pData->RefreshRate;

        if (!umd_valid_kmd_surface(&desc))
            goto fail_invalid;

        D3DDDI_ALLOCATIONINFO alloc_info;
        umd_zero(&alloc_info, sizeof(alloc_info));
        alloc_info.pPrivateDriverData = &desc;
        alloc_info.PrivateDriverDataSize = sizeof(desc);
        if (pData->Flags.Primary) {
            alloc_info.Flags.Primary = 1u;
            alloc_info.VidPnSourceId = pData->VidPnSourceId;
        } else {
            alloc_info.VidPnSourceId = D3DDDI_ID_NOTAPPLICABLE;
        }

        D3DDDICB_ALLOCATE alloc_cb;
        umd_zero(&alloc_cb, sizeof(alloc_cb));
        alloc_cb.hResource = res->hRTResource;
        alloc_cb.NumAllocations = 1u;
        alloc_cb.pAllocationInfo = &alloc_info;

        HRESULT hr = dev->cb.pfnAllocateCb(dev->hRTDevice, &alloc_cb);
        if (FAILED(hr)) {
            if (res->has_km_alloc) {
                D3DDDICB_DEALLOCATE dealloc_cb;
                umd_zero(&dealloc_cb, sizeof(dealloc_cb));
                dealloc_cb.hResource = res->hRTResource;
                (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &dealloc_cb);
            }
            umd_free(res);
            return hr;
        }

        sub->hAllocation = alloc_info.hAllocation;
        sub->pitch = desc.pitch;
        sub->byte_size = desc.pitch * desc.height;
        sub->has_km_alloc = TRUE;
        res->hKMResource = alloc_cb.hKMResource;
        res->has_km_alloc = TRUE;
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
            if (desc.type == G7_KMD_STDALLOC_SHAREDPRIMARY)
                res->flags.Primary = 1u;
        }
        G7_SUBRES *sub = &res->subs[k];
        sub->hAllocation = oi->hAllocation;
        sub->width = desc.width;
        sub->height = desc.height;
        sub->pitch = desc.pitch;
        sub->byte_size = desc.pitch * desc.height;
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

    G7_SUBRES *sub = &res->subs[pData->SubResourceIndex];

    /* Preallocated runtime system memory lock: synchronization notification only. */
    if (pData->Flags.NotifyOnly) {
        sub->app_locked++;
        return S_OK;
    }

    /* Validate requested sub-range / sub-area BEFORE acquiring any kernel lock. */
    SIZE_T byte_offset = 0u;
    if (res->is_linear_buffer) {
        if (pData->Flags.RangeValid) {
            if (pData->Range.Offset > sub->byte_size ||
                pData->Range.Size > sub->byte_size - pData->Range.Offset)
                return E_INVALIDARG;
            byte_offset = (SIZE_T)pData->Range.Offset;
        }
    } else {
        if (pData->Flags.AreaValid) {
            if (pData->Area.left < 0 || pData->Area.top < 0 ||
                (UINT)pData->Area.left >= sub->width || (UINT)pData->Area.top >= sub->height)
                return E_INVALIDARG;
#ifdef G7_LAB_PS20
            UINT bpp = res->is_depth_stencil ? umd_depth_bpp(res->format) : 4u;
            if (bpp == 0u)
                return D3DDDIERR_INVALIDCALL;
#else
            UINT bpp = 4u;
#endif
            byte_offset = (SIZE_T)pData->Area.top * (SIZE_T)sub->pitch +
                          (SIZE_T)pData->Area.left * (SIZE_T)bpp;
        }
    }

    VOID *base_ptr = NULL;

    if (!sub->has_km_alloc) {
        if (!sub->sys_ptr)
            return D3DDDIERR_INVALIDCALL;
        base_ptr = sub->sys_ptr;
        sub->app_ptr = base_ptr;
        sub->app_locked++;
    } else {
        if (sub->app_locked) {
            base_ptr = sub->app_ptr;
            sub->app_locked++;
        } else {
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
        }
    }

    pData->pSurfData = (UINT8 *)base_ptr + byte_offset;
    if (res->is_linear_buffer) {
        pData->Pitch = sub->byte_size;
        pData->SlicePitch = 0u;
    } else {
        pData->Pitch = sub->pitch;
        pData->SlicePitch = sub->byte_size;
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
            return dev->cb.pfnUnlockCb(dev->hRTDevice, &unlock_cb);
        }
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
    if (!umd_get_device(hDevice))
        return E_INVALIDARG;
    /* All rendering completes synchronously on CPU; never call pfnRenderCb (G7Render is unsupported). */
    return S_OK;
}

static HRESULT APIENTRY G7UmdPresent(HANDLE hDevice, CONST D3DDDIARG_PRESENT *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !dev->hContext)
        return E_INVALIDARG;

    D3DKMT_HANDLE h_src = 0u;
    D3DKMT_HANDLE h_dst = 0u;

    if (pData->hSrcResource) {
        G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
        if (!src || src->is_depth_stencil || pData->SrcSubResourceIndex >= src->surf_count)
            return D3DDDIERR_INVALIDHANDLE;
        G7_SUBRES *sub = &src->subs[pData->SrcSubResourceIndex];
        if (!sub->has_km_alloc)
            return D3DDDIERR_INVALIDCALL;
        if (sub->app_locked)
            return D3DDDIERR_CANTRENDERLOCKEDALLOCATION;
        h_src = sub->hAllocation;
    } else if (!pData->Flags.ColorFill) {
        return E_INVALIDARG;
    }

    if (pData->hDstResource) {
        G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
        if (!dst || dst->is_depth_stencil || pData->DstSubResourceIndex >= dst->surf_count)
            return D3DDDIERR_INVALIDHANDLE;
        G7_SUBRES *sub = &dst->subs[pData->DstSubResourceIndex];
        if (!sub->has_km_alloc)
            return D3DDDIERR_INVALIDCALL;
        if (sub->app_locked)
            return D3DDDIERR_CANTRENDERLOCKEDALLOCATION;
        h_dst = sub->hAllocation;
    }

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

static HRESULT APIENTRY G7UmdColorFill(HANDLE hDevice, CONST D3DDDIARG_COLORFILL *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_RESOURCE *res = umd_find_resource(dev, pData->hResource);
    if (!res || res->is_linear_buffer || res->is_depth_stencil ||
        pData->SubResourceIndex >= res->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

    G7_MAPPED_SUBRES map;
    HRESULT hr = umd_map_subres(dev, res, pData->SubResourceIndex, FALSE, TRUE, &map);
    if (FAILED(hr))
        return hr;

    RECT clipped;
    if (umd_clip_rect(pData->DstRect, 0, 0, (LONG)map.width, (LONG)map.height, &clipped)) {
        UINT32 color = (UINT32)pData->Color;
        if (res->format == D3DDDIFMT_X8R8G8B8)
            color |= 0xFF000000u;
        umd_fill_rect32((UINT8 *)map.ptr, map.pitch, clipped, color);
    }

    umd_unmap_subres(dev, &map);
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

    if (clear_color && (!dev->rt0 || dev->rt0_sub >= dev->rt0->surf_count))
        return D3DDDIERR_INVALIDCALL;
    if (clear_z || clear_s) {
        if (!dev->ds || dev->ds_sub >= dev->ds->surf_count || !dev->ds->is_depth_stencil)
            return D3DDDIERR_INVALIDCALL;
        if (clear_s && !umd_depth_has_stencil(dev->ds->format))
            return D3DDDIERR_INVALIDCALL;
    }

    if (clear_color) {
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
        umd_unmap_subres(dev, &map);
    }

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
#endif

static HRESULT umd_blt_2d(G7_DEVICE *dev,
                          G7_RESOURCE *src_res, UINT src_sub, RECT sr,
                          G7_RESOURCE *dst_res, UINT dst_sub, RECT dr,
                          BOOLEAN mirror_x, BOOLEAN mirror_y,
                          BOOLEAN src_ckey, UINT32 ckey,
                          BOOLEAN linear) {
#ifndef G7_LAB_PS20
    (void)linear;
#endif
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

    G7_MAPPED_SUBRES smap, dmap;
    HRESULT hr = umd_map_subres(dev, dst_res, dst_sub, same_sub ? FALSE : FALSE,
                                same_sub ? FALSE : TRUE, &dmap);
    if (FAILED(hr))
        return hr;

    if (same_sub) {
        smap = dmap;
        smap.km_locked = FALSE;
    } else {
        hr = umd_map_subres(dev, src_res, src_sub, TRUE, FALSE, &smap);
        if (FAILED(hr)) {
            umd_unmap_subres(dev, &dmap);
            return hr;
        }
    }

    UINT sw = (UINT)(sr.right - sr.left);
    UINT sh = (UINT)(sr.bottom - sr.top);
    UINT dw = (UINT)(dr.right - dr.left);
    UINT dh = (UINT)(dr.bottom - dr.top);
    UINT32 alpha_or = (dst_res->format == D3DDDIFMT_X8R8G8B8 ||
                       src_res->format == D3DDDIFMT_X8R8G8B8)
                          ? 0xFF000000u
                          : 0u;

    /* Fast path: 1:1 non-mirrored, non-colorkey copy with overlap safety.
     * At 1:1 scale, texel-center linear sampling is identical to exact copy. */
    if (sw == dw && sh == dh && !mirror_x && !mirror_y && !src_ckey) {
        BOOLEAN reverse_y = (same_sub && dr.top > sr.top) ? TRUE : FALSE;
        for (UINT line = 0u; line < dh; line++) {
            UINT y = reverse_y ? (dh - 1u - line) : line;
            const UINT32 *src_row =
                (const UINT32 *)((const UINT8 *)smap.ptr +
                                 (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)smap.pitch) + sr.left;
            UINT32 *dst_row =
                (UINT32 *)((UINT8 *)dmap.ptr +
                           (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dmap.pitch) + dr.left;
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
        if (!same_sub)
            umd_unmap_subres(dev, &smap);
        umd_unmap_subres(dev, &dmap);
        return S_OK;
    }

    /* General path: point or bilinear stretch, mirror, and/or src color key.
     * If blitting within the same subresource with transform, copy source rect first. */
    UINT32 *scratch = NULL;
    const UINT8 *src_base = (const UINT8 *)smap.ptr;
    UINT src_pitch = smap.pitch;
    LONG src_ox = sr.left;
    LONG src_oy = sr.top;

    if (same_sub) {
        SIZE_T scratch_bytes = (SIZE_T)sw * (SIZE_T)sh * 4u;
        scratch = (UINT32 *)umd_alloc(scratch_bytes);
        if (!scratch) {
            umd_unmap_subres(dev, &dmap);
            return E_OUTOFMEMORY;
        }
        for (UINT y = 0u; y < sh; y++) {
            const UINT32 *src_row =
                (const UINT32 *)((const UINT8 *)smap.ptr +
                                 (SIZE_T)(sr.top + (LONG)y) * (SIZE_T)smap.pitch) + sr.left;
            umd_copy(scratch + (SIZE_T)y * (SIZE_T)sw, src_row, (SIZE_T)sw * 4u);
        }
        src_base = (const UINT8 *)scratch;
        src_pitch = sw * 4u;
        src_ox = 0;
        src_oy = 0;
    }

#ifdef G7_LAB_PS20
    if (linear && !src_ckey && (sw != dw || sh != dh)) {
        double scale_x = (double)sw / (double)dw;
        double scale_y = (double)sh / (double)dh;
        for (UINT y = 0u; y < dh; y++) {
            UINT y0 = 0u, y1 = 0u, wy = 0u;
            umd_blt_linear_axis(y, dh, sh, mirror_y, scale_y, &y0, &y1, &wy);
            UINT iwy = 256u - wy;
            const UINT32 *row0 =
                (const UINT32 *)(src_base + (SIZE_T)(src_oy + (LONG)y0) * (SIZE_T)src_pitch) +
                src_ox;
            const UINT32 *row1 =
                (const UINT32 *)(src_base + (SIZE_T)(src_oy + (LONG)y1) * (SIZE_T)src_pitch) +
                src_ox;
            UINT32 *dst_row =
                (UINT32 *)((UINT8 *)dmap.ptr + (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dmap.pitch) +
                dr.left;
            for (UINT x = 0u; x < dw; x++) {
                UINT x0 = 0u, x1 = 0u, wx = 0u;
                umd_blt_linear_axis(x, dw, sw, mirror_x, scale_x, &x0, &x1, &wx);
                UINT iwx = 256u - wx;
                UINT32 w00 = iwx * iwy;
                UINT32 w10 = wx * iwy;
                UINT32 w01 = iwx * wy;
                UINT32 w11 = wx * wy;
                UINT32 p00 = row0[x0];
                UINT32 p10 = row0[x1];
                UINT32 p01 = row1[x0];
                UINT32 p11 = row1[x1];
                UINT32 b = ((p00 & 0xFFu) * w00 + (p10 & 0xFFu) * w10 +
                            (p01 & 0xFFu) * w01 + (p11 & 0xFFu) * w11 + 32768u) >> 16u;
                UINT32 g = (((p00 >> 8u) & 0xFFu) * w00 + ((p10 >> 8u) & 0xFFu) * w10 +
                            ((p01 >> 8u) & 0xFFu) * w01 + ((p11 >> 8u) & 0xFFu) * w11 + 32768u) >>
                           16u;
                UINT32 r = (((p00 >> 16u) & 0xFFu) * w00 + ((p10 >> 16u) & 0xFFu) * w10 +
                            ((p01 >> 16u) & 0xFFu) * w01 + ((p11 >> 16u) & 0xFFu) * w11 + 32768u) >>
                           16u;
                UINT32 a = alpha_or ? 0xFFu
                                    : ((((p00 >> 24u) & 0xFFu) * w00 +
                                        ((p10 >> 24u) & 0xFFu) * w10 +
                                        ((p01 >> 24u) & 0xFFu) * w01 +
                                        ((p11 >> 24u) & 0xFFu) * w11 + 32768u) >>
                                       16u);
                dst_row[x] = (a << 24u) | (r << 16u) | (g << 8u) | b;
            }
        }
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
                (UINT32 *)((UINT8 *)dmap.ptr + (SIZE_T)(dr.top + (LONG)y) * (SIZE_T)dmap.pitch) +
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
    if (!same_sub)
        umd_unmap_subres(dev, &smap);
    umd_unmap_subres(dev, &dmap);
    return S_OK;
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

    G7_MAPPED_SUBRES smap, dmap;
    HRESULT hr = umd_map_subres(dev, dst_res, dst_sub, FALSE, same_sub ? FALSE : TRUE, &dmap);
    if (FAILED(hr))
        return hr;

    if (same_sub) {
        smap = dmap;
        smap.km_locked = FALSE;
    } else {
        hr = umd_map_subres(dev, src_res, src_sub, TRUE, FALSE, &smap);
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
        pData->SrcSubResourceIndex >= src->surf_count ||
        pData->DstSubResourceIndex >= dst->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

#ifdef G7_LAB_PS20
    BOOLEAN linear = (pData->Flags.Linear && !pData->Flags.Point) ? TRUE : FALSE;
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
    if (pData->CubeMapFace != 0u)
        return D3DDDIERR_NOTAVAILABLE;

    G7_RESOURCE *src = umd_find_resource(dev, pData->hSrcResource);
    G7_RESOURCE *dst = umd_find_resource(dev, pData->hDstResource);
    if (!src || !dst || src->is_linear_buffer || dst->is_linear_buffer ||
        src->is_depth_stencil || dst->is_depth_stencil)
        return D3DDDIERR_INVALIDHANDLE;

    if (pData->SrcRect.left < 0 || pData->SrcRect.top < 0 ||
        pData->SrcRect.right <= pData->SrcRect.left ||
        pData->SrcRect.bottom <= pData->SrcRect.top ||
        pData->DstPoint.x < 0 || pData->DstPoint.y < 0)
        return E_INVALIDARG;

    RECT dr = {
        pData->DstPoint.x,
        pData->DstPoint.y,
        pData->DstPoint.x + (pData->SrcRect.right - pData->SrcRect.left),
        pData->DstPoint.y + (pData->SrcRect.bottom - pData->SrcRect.top),
    };
    HRESULT hr = umd_blt_2d(dev, src, 0u, pData->SrcRect, dst, 0u, dr,
                            FALSE, FALSE, FALSE, 0u, FALSE);
    if (FAILED(hr) || src->surf_count <= 1u || dst->surf_count <= 1u)
        return hr;

    /* Per WDDM TexBlt semantics, propagate matching lower mip levels when both
     * 2D textures carry sublevels of identical top-level dimensions. */
    if (src->subs[0].width != dst->subs[0].width || src->subs[0].height != dst->subs[0].height)
        return hr;

    UINT levels = (src->surf_count < dst->surf_count) ? src->surf_count : dst->surf_count;
    for (UINT k = 1u; k < levels; k++) {
        if (src->subs[k].width != dst->subs[k].width ||
            src->subs[k].height != dst->subs[k].height)
            break;
        LONG max_w = (LONG)src->subs[k].width;
        LONG max_h = (LONG)src->subs[k].height;
        LONG sr_l = pData->SrcRect.left >> k;
        LONG sr_t = pData->SrcRect.top >> k;
        LONG sr_r = (pData->SrcRect.right + (LONG)((1u << k) - 1u)) >> k;
        LONG sr_b = (pData->SrcRect.bottom + (LONG)((1u << k) - 1u)) >> k;
        if (sr_l >= max_w) sr_l = max_w - 1;
        if (sr_t >= max_h) sr_t = max_h - 1;
        if (sr_r > max_w) sr_r = max_w;
        if (sr_b > max_h) sr_b = max_h;
        if (sr_r <= sr_l) sr_r = sr_l + 1;
        if (sr_b <= sr_t) sr_b = sr_t + 1;

        LONG dx = pData->DstPoint.x >> k;
        LONG dy = pData->DstPoint.y >> k;
        if (dx >= max_w) dx = max_w - 1;
        if (dy >= max_h) dy = max_h - 1;
        LONG dw_k = sr_r - sr_l;
        LONG dh_k = sr_b - sr_t;
        if (dx + dw_k > max_w) {
            dw_k = max_w - dx;
            sr_r = sr_l + dw_k;
        }
        if (dy + dh_k > max_h) {
            dh_k = max_h - dy;
            sr_b = sr_t + dh_k;
        }
        RECT sr_k = { sr_l, sr_t, sr_r, sr_b };
        RECT dr_k = { dx, dy, dx + dw_k, dy + dh_k };
        hr = umd_blt_2d(dev, src, k, sr_k, dst, k, dr_k, FALSE, FALSE, FALSE, 0u, FALSE);
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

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
    return S_OK;
}
