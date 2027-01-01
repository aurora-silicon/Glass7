/* Software fixed-function D3D9 rasterizer, pipeline state, queries, and state blocks. */

#ifdef G7_LAB_PS20
static void umd_matrix_identity(D3DMATRIX *m) {
    umd_zero(m, sizeof(*m));
    m->_11 = 1.0f;
    m->_22 = 1.0f;
    m->_33 = 1.0f;
    m->_44 = 1.0f;
}

static void umd_matrix_mul(const D3DMATRIX *a, const D3DMATRIX *b, D3DMATRIX *out) {
    D3DMATRIX r;
    for (UINT row = 0u; row < 4u; row++) {
        for (UINT col = 0u; col < 4u; col++) {
            r.m[row][col] = a->m[row][0] * b->m[0][col] +
                            a->m[row][1] * b->m[1][col] +
                            a->m[row][2] * b->m[2][col] +
                            a->m[row][3] * b->m[3][col];
        }
    }
    *out = r;
}

static void umd_vec4_mul_matrix(const FLOAT v[4], const D3DMATRIX *m, FLOAT out[4]) {
    FLOAT r[4];
    for (UINT col = 0u; col < 4u; col++) {
        r[col] = v[0] * m->m[0][col] +
                 v[1] * m->m[1][col] +
                 v[2] * m->m[2][col] +
                 v[3] * m->m[3][col];
    }
    out[0] = r[0];
    out[1] = r[1];
    out[2] = r[2];
    out[3] = r[3];
}
#endif

static void g7_umd_init_state(G7_PIPELINE_STATE *st) {
    umd_zero(st, sizeof(*st));

    st->rs[D3DDDIRS_ZENABLE] = D3DZB_FALSE;
    st->rs[D3DDDIRS_FILLMODE] = D3DFILL_SOLID;
    st->rs[D3DDDIRS_SHADEMODE] = D3DSHADE_GOURAUD;
#ifdef G7_LAB_PS20
    st->rs[D3DDDIRS_ZWRITEENABLE] = TRUE;
    st->rs[D3DDDIRS_CLIPPING] = TRUE;
    st->rs[D3DDDIRS_LIGHTING] = TRUE;
    umd_matrix_identity(&st->world);
    umd_matrix_identity(&st->view);
    umd_matrix_identity(&st->proj);
#else
    st->rs[D3DDDIRS_ZWRITEENABLE] = FALSE;
#endif
    st->rs[D3DDDIRS_ALPHATESTENABLE] = FALSE;
    st->rs[D3DDDIRS_LASTPIXEL] = TRUE;
    st->rs[D3DDDIRS_SRCBLEND] = D3DBLEND_ONE;
    st->rs[D3DDDIRS_DESTBLEND] = D3DBLEND_ZERO;
    st->rs[D3DDDIRS_CULLMODE] = D3DCULL_CCW;
    st->rs[D3DDDIRS_ZFUNC] = D3DCMP_LESSEQUAL;
    st->rs[D3DDDIRS_ALPHAREF] = 0u;
    st->rs[D3DDDIRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    st->rs[D3DDDIRS_ALPHABLENDENABLE] = FALSE;
    st->rs[D3DDDIRS_TEXTUREFACTOR] = 0xFFFFFFFFu;
    st->rs[D3DDDIRS_COLORWRITEENABLE] = 0x0Fu;
    st->rs[D3DDDIRS_BLENDOP] = D3DBLENDOP_ADD;
    st->rs[D3DDDIRS_SCISSORTESTENABLE] = FALSE;
#ifdef G7_LAB_PS20
    st->rs[D3DDDIRS_STENCILENABLE] = FALSE;
    st->rs[D3DDDIRS_STENCILFAIL] = D3DSTENCILOP_KEEP;
    st->rs[D3DDDIRS_STENCILZFAIL] = D3DSTENCILOP_KEEP;
    st->rs[D3DDDIRS_STENCILPASS] = D3DSTENCILOP_KEEP;
    st->rs[D3DDDIRS_STENCILFUNC] = D3DCMP_ALWAYS;
    st->rs[D3DDDIRS_STENCILREF] = 0u;
    st->rs[D3DDDIRS_STENCILMASK] = 0xFFFFFFFFu;
    st->rs[D3DDDIRS_STENCILWRITEMASK] = 0xFFFFFFFFu;
    st->rs[D3DDDIRS_SLOPESCALEDEPTHBIAS] = 0u;
    st->rs[D3DDDIRS_TWOSIDEDSTENCILMODE] = FALSE;
    st->rs[D3DDDIRS_CCW_STENCILFAIL] = D3DSTENCILOP_KEEP;
    st->rs[D3DDDIRS_CCW_STENCILZFAIL] = D3DSTENCILOP_KEEP;
    st->rs[D3DDDIRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
    st->rs[D3DDDIRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    st->rs[D3DDDIRS_BLENDFACTOR] = 0xFFFFFFFFu;
    st->rs[D3DDDIRS_DEPTHBIAS] = 0u;
    st->rs[D3DDDIRS_SEPARATEALPHABLENDENABLE] = FALSE;
    st->rs[D3DDDIRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    st->rs[D3DDDIRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    st->rs[D3DDDIRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
#endif

    for (UINT s = 0u; s < G7_MAX_TEX_STAGES; s++) {
        st->tss[s][D3DDDITSS_COLOROP] = (s == 0u) ? D3DTOP_MODULATE : D3DTOP_DISABLE;
        st->tss[s][D3DDDITSS_COLORARG1] = D3DTA_TEXTURE;
        st->tss[s][D3DDDITSS_COLORARG2] = D3DTA_CURRENT;
        st->tss[s][D3DDDITSS_ALPHAOP] = (s == 0u) ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
        st->tss[s][D3DDDITSS_ALPHAARG1] = D3DTA_TEXTURE;
        st->tss[s][D3DDDITSS_ALPHAARG2] = D3DTA_CURRENT;
        st->tss[s][D3DDDITSS_TEXCOORDINDEX] = s;
        st->tss[s][D3DDDITSS_ADDRESSU] = D3DTADDRESS_WRAP;
        st->tss[s][D3DDDITSS_ADDRESSV] = D3DTADDRESS_WRAP;
        st->tss[s][D3DDDITSS_ADDRESSW] = D3DTADDRESS_WRAP;
        st->tss[s][D3DDDITSS_BORDERCOLOR] = 0u;
        st->tss[s][D3DDDITSS_MAGFILTER] = D3DDDITEXF_POINT;
        st->tss[s][D3DDDITSS_MINFILTER] = D3DDDITEXF_POINT;
        st->tss[s][D3DDDITSS_MIPFILTER] = D3DDDITEXF_NONE;
        st->tss[s][D3DDDITSS_MAXANISOTROPY] = 1;
        st->tss[s][D3DDDITSS_CONSTANT] = 0xFFFFFFFFu;
    }

    st->min_z = 0.0f;
    st->max_z = 1.0f;
    for (UINT i = 0u; i < G7_MAX_STREAMS; i++)
        st->streams[i].freq = 1u;
}

static G7_PIPELINE_STATE *umd_edit_state(G7_DEVICE *dev) {
    return (dev->recording_sb && dev->active_sb) ? &dev->active_sb->state : &dev->state;
}

static HRESULT APIENTRY G7UmdSetRenderTarget(HANDLE hDevice,
                                             CONST D3DDDIARG_SETRENDERTARGET *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (pData->RenderTargetIndex != 0u)
        return D3DDDIERR_NOTAVAILABLE;

    if (!pData->hRenderTarget) {
        dev->rt0 = NULL;
        dev->rt0_sub = 0u;
        return S_OK;
    }

    G7_RESOURCE *rt = umd_find_resource(dev, pData->hRenderTarget);
    if (!rt || rt->is_linear_buffer || rt->is_depth_stencil ||
        pData->SubResourceIndex >= rt->surf_count)
        return D3DDDIERR_INVALIDHANDLE;

    dev->rt0 = rt;
    dev->rt0_sub = pData->SubResourceIndex;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetDepthStencil(HANDLE hDevice,
                                             CONST D3DDDIARG_SETDEPTHSTENCIL *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (!pData->hZBuffer) {
        dev->ds = NULL;
        dev->ds_sub = 0u;
        return S_OK;
    }
#ifdef G7_LAB_PS20
    G7_RESOURCE *ds = umd_find_resource(dev, pData->hZBuffer);
    if (!ds || ds->is_linear_buffer || !ds->is_depth_stencil || ds->surf_count == 0u)
        return D3DDDIERR_INVALIDHANDLE;
    dev->ds = ds;
    dev->ds_sub = 0u;
    return S_OK;
#else
    return D3DDDIERR_NOTAVAILABLE;
#endif
}

static HRESULT APIENTRY G7UmdSetRenderState(HANDLE hDevice, CONST D3DDDIARG_RENDERSTATE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    if (pData->State == D3DDDIRS_SCENECAPTURE) {
        dev->in_scene = pData->Value ? TRUE : FALSE;
        return S_OK;
    }

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if ((UINT)pData->State < G7_MAX_RENDER_STATES)
        st->rs[(UINT)pData->State] = pData->Value;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetViewport(HANDLE hDevice, CONST D3DDDIARG_VIEWPORTINFO *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    st->viewport = *pData;
    st->has_viewport = TRUE;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetZRange(HANDLE hDevice, CONST D3DDDIARG_ZRANGE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    st->min_z = pData->MinZ;
    st->max_z = pData->MaxZ;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetScissorRect(HANDLE hDevice, CONST RECT *pRect) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pRect)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    st->scissor = *pRect;
    st->has_scissor = TRUE;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetTexture(HANDLE hDevice, UINT Stage, HANDLE hTexture) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (Stage >= G7_MAX_TEX_STAGES)
        return hTexture ? D3DDDIERR_NOTAVAILABLE : S_OK;

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if (!hTexture) {
        st->textures[Stage] = NULL;
        return S_OK;
    }

    G7_RESOURCE *tex = umd_find_resource(dev, hTexture);
    if (!tex || tex->is_linear_buffer || tex->is_depth_stencil)
        return D3DDDIERR_INVALIDHANDLE;

    st->textures[Stage] = tex;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetTextureStageState(HANDLE hDevice,
                                                  CONST D3DDDIARG_TEXTURESTAGESTATE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (pData->Stage >= G7_MAX_TEX_STAGES) {
        if (pData->State == D3DDDITSS_COLOROP || pData->State == D3DDDITSS_ALPHAOP)
            return (pData->Value == D3DTOP_DISABLE) ? S_OK : D3DDDIERR_NOTAVAILABLE;
        return S_OK;
    }

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if ((UINT)pData->State < G7_MAX_TSS_STATES)
        st->tss[pData->Stage][(UINT)pData->State] = pData->Value;
    return S_OK;
}

static BOOLEAN umd_tss_op_supported(UINT op) {
    switch (op) {
    case D3DTOP_DISABLE:
    case D3DTOP_SELECTARG1:
    case D3DTOP_SELECTARG2:
    case D3DTOP_MODULATE:
    case D3DTOP_MODULATE2X:
    case D3DTOP_MODULATE4X:
    case D3DTOP_ADD:
    case D3DTOP_ADDSIGNED:
    case D3DTOP_SUBTRACT:
        return TRUE;
    default:
        return FALSE;
    }
}

#ifdef G7_LAB_PS20
#define G7_TEXTURE_INPUTS 2u
#else
#define G7_TEXTURE_INPUTS 1u
#endif

static BOOLEAN umd_stages_supported(const G7_PIPELINE_STATE *st) {
#ifdef G7_LAB_PS20
    if (st->ps) return TRUE;
#endif
    for (UINT i = 0; i < G7_MAX_TEX_STAGES; ++i) {
        const UINT *stage = st->tss[i];
        if (stage[D3DDDITSS_COLOROP] == D3DTOP_DISABLE) break;
        if (i >= G7_TEXTURE_INPUTS || stage[D3DDDITSS_TEXCOORDINDEX] >= G7_TEXTURE_INPUTS ||
            !umd_tss_op_supported(stage[D3DDDITSS_COLOROP]) ||
            !umd_tss_op_supported(stage[D3DDDITSS_ALPHAOP])) return FALSE;
    }
    return TRUE;
}

static HRESULT APIENTRY G7UmdValidateDevice(HANDLE hDevice,
                                            D3DDDIARG_VALIDATETEXTURESTAGESTATE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (!umd_stages_supported(&dev->state)) {
        pData->NumPasses = 0u;
        return D3DDDIERR_NOTAVAILABLE;
    }

    pData->NumPasses = 1u;
    return S_OK;
}

static HRESULT APIENTRY G7UmdCreateVertexShaderDecl(HANDLE hDevice,
                                                    D3DDDIARG_CREATEVERTEXSHADERDECL *pData,
                                                    CONST D3DDDIVERTEXELEMENT *pElements) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (pData->NumVertexElements > G7_MAX_VDECL_ELEMENTS ||
        (pData->NumVertexElements > 0u && !pElements))
        return E_INVALIDARG;

    G7_VDECL *vd = (G7_VDECL *)umd_alloc(sizeof(*vd));
    if (!vd)
        return E_OUTOFMEMORY;

    vd->magic = G7_MAGIC_VDECL;
    vd->count = pData->NumVertexElements;
    for (UINT i = 0u; i < pData->NumVertexElements; i++) {
#ifdef G7_LAB_PS20
        if (pElements[i].Stream == 0xFFu && pElements[i].Type == D3DDECLTYPE_UNUSED) {
            vd->count = i;
            break;
        }
        if (pElements[i].Method != D3DDECLMETHOD_DEFAULT) {
            umd_free(vd);
            return D3DDDIERR_NOTAVAILABLE;
        }
        if (pElements[i].Type != D3DDECLTYPE_FLOAT1 &&
            pElements[i].Type != D3DDECLTYPE_FLOAT2 &&
            pElements[i].Type != D3DDECLTYPE_FLOAT3 &&
            pElements[i].Type != D3DDECLTYPE_FLOAT4 &&
            pElements[i].Type != D3DDECLTYPE_D3DCOLOR &&
            pElements[i].Type != D3DDECLTYPE_SHORT2 &&
            pElements[i].Type != D3DDECLTYPE_SHORT4) {
            umd_free(vd);
            return D3DDDIERR_NOTAVAILABLE;
        }
#endif
        if (pElements[i].Stream >= G7_MAX_STREAMS) {
            umd_free(vd);
            return D3DDDIERR_NOTAVAILABLE;
        }
        vd->elems[i].stream = pElements[i].Stream;
        vd->elems[i].offset = pElements[i].Offset;
        vd->elems[i].type = pElements[i].Type;
        vd->elems[i].usage = pElements[i].Usage;
        vd->elems[i].usage_index = pElements[i].UsageIndex;
    }

    vd->next = dev->vdecls;
    dev->vdecls = vd;
    pData->ShaderHandle = (HANDLE)vd;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetVertexShaderDecl(HANDLE hDevice, HANDLE hShader) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if (!hShader) {
        st->vdecl = NULL;
        st->fvf = 0u;
        st->use_fvf = FALSE;
        return S_OK;
    }

    G7_VDECL *vd = umd_find_vdecl(dev, hShader);
    if (vd) {
        st->vdecl = vd;
        st->fvf = 0u;
        st->use_fvf = FALSE;
        return S_OK;
    }

    /* Fallback if runtime supplies a legacy 32-bit FVF code directly. */
    ULONG_PTR raw = (ULONG_PTR)hShader;
    if ((raw & ~0xFFFFFFFFULL) == 0u) {
        st->vdecl = NULL;
        st->fvf = (UINT)raw;
        st->use_fvf = TRUE;
        return S_OK;
    }

    return D3DDDIERR_INVALIDHANDLE;
}

static HRESULT APIENTRY G7UmdDeleteVertexShaderDecl(HANDLE hDevice, HANDLE hShader) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (!hShader)
        return S_OK;

    G7_VDECL **pp = &dev->vdecls;
    while (*pp) {
        if ((HANDLE)(*pp) == hShader && (*pp)->magic == G7_MAGIC_VDECL) {
            G7_VDECL *vd = *pp;
            *pp = vd->next;
            if (dev->state.vdecl == vd)
                dev->state.vdecl = NULL;
            for (G7_STATEBLOCK *sb = dev->stateblocks; sb; sb = sb->next)
                if (sb->state.vdecl == vd)
                    sb->state.vdecl = NULL;
            vd->magic = 0u;
            umd_free(vd);
            return S_OK;
        }
        pp = &(*pp)->next;
    }
    return D3DDDIERR_INVALIDHANDLE;
}

#ifdef G7_LAB_PS20
static HRESULT APIENTRY G7UmdCreateVertexShaderFunc(HANDLE hDevice,
                                                    D3DDDIARG_CREATEVERTEXSHADERFUNC *pData,
                                                    CONST UINT *pCode) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !pCode || !pData->Size || (pData->Size % sizeof(UINT)) != 0u)
        return E_INVALIDARG;
    if (pData->Size > UMD_VS_MAX_WORDS * sizeof(UINT))
        return D3DDDIERR_NOTAVAILABLE;

    G7_VERTEX_SHADER *vs = (G7_VERTEX_SHADER *)umd_alloc(sizeof(*vs) + pData->Size);
    if (!vs)
        return E_OUTOFMEMORY;

    vs->magic = G7_MAGIC_VSHADER;
    vs->words = pData->Size / sizeof(UINT);
    umd_copy(vs->code, pCode, pData->Size);
    if (!umd_vs_validate_and_parse(vs)) {
        vs->magic = 0u;
        umd_free(vs);
        return D3DDDIERR_NOTAVAILABLE;
    }

    vs->next = dev->vshaders;
    dev->vshaders = vs;
    pData->ShaderHandle = (HANDLE)vs;
    return S_OK;
}

static HRESULT APIENTRY G7UmdDeleteVertexShaderFunc(HANDLE hDevice, HANDLE hShader) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (!hShader)
        return S_OK;

    G7_VERTEX_SHADER **pp = &dev->vshaders;
    while (*pp) {
        if ((HANDLE)(*pp) == hShader && (*pp)->magic == G7_MAGIC_VSHADER) {
            G7_VERTEX_SHADER *vs = *pp;
            *pp = vs->next;
            if (dev->state.vs == vs)
                dev->state.vs = NULL;
            for (G7_STATEBLOCK *sb = dev->stateblocks; sb; sb = sb->next) {
                if (sb->state.vs == vs)
                    sb->state.vs = NULL;
            }
            vs->magic = 0u;
            umd_free(vs);
            return S_OK;
        }
        pp = &(*pp)->next;
    }
    return D3DDDIERR_INVALIDHANDLE;
}

static HRESULT APIENTRY G7UmdSetVertexShaderFunc(HANDLE hDevice, HANDLE hShader) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (!hShader) {
        umd_edit_state(dev)->vs = NULL;
        return S_OK;
    }
    G7_VERTEX_SHADER *vs = umd_find_vshader(dev, hShader);
    if (!vs)
        return D3DDDIERR_INVALIDHANDLE;
    umd_edit_state(dev)->vs = vs;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetVertexShaderConst(HANDLE hDevice,
                                                  CONST D3DDDIARG_SETVERTEXSHADERCONST *pData,
                                                  CONST VOID *pValues) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (pData->Count == 0u)
        return (pData->Register <= G7_MAX_VS_CONSTS) ? S_OK : E_INVALIDARG;
    if (!pValues || pData->Register >= G7_MAX_VS_CONSTS ||
        pData->Count > G7_MAX_VS_CONSTS - pData->Register)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    umd_copy(st->vs_constants[pData->Register], pValues,
             (SIZE_T)pData->Count * sizeof(st->vs_constants[0]));
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetVertexShaderConstB(HANDLE hDevice,
                                                   CONST D3DDDIARG_SETVERTEXSHADERCONSTB *data,
                                                   CONST BOOL *values) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !data || data->Register > 16 || data->Count > 16 - data->Register ||
        (data->Count && !values)) return E_INVALIDARG;
    if (data->Count)
        umd_copy(&umd_edit_state(dev)->vs_bool[data->Register], values, data->Count * sizeof(BOOL));
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetTransform(HANDLE hDevice, CONST D3DDDIARG_SETTRANSFORM *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if (pData->TransformType == D3DTS_WORLD) {
        st->world = pData->Matrix;
        return S_OK;
    }
    if (pData->TransformType == D3DTS_VIEW) {
        st->view = pData->Matrix;
        return S_OK;
    }
    if (pData->TransformType == D3DTS_PROJECTION) {
        st->proj = pData->Matrix;
        return S_OK;
    }
    if (pData->TransformType >= D3DTS_TEXTURE0 && pData->TransformType <= D3DTS_TEXTURE7)
        return S_OK;
    return D3DDDIERR_NOTAVAILABLE;
}

static HRESULT APIENTRY G7UmdMultiplyTransform(HANDLE hDevice,
                                               CONST D3DDDIARG_MULTIPLYTRANSFORM *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if (pData->TransformType == D3DTS_WORLD) {
        umd_matrix_mul(&pData->Matrix, &st->world, &st->world);
        return S_OK;
    }
    if (pData->TransformType == D3DTS_VIEW) {
        umd_matrix_mul(&pData->Matrix, &st->view, &st->view);
        return S_OK;
    }
    if (pData->TransformType == D3DTS_PROJECTION) {
        umd_matrix_mul(&pData->Matrix, &st->proj, &st->proj);
        return S_OK;
    }
    if (pData->TransformType >= D3DTS_TEXTURE0 && pData->TransformType <= D3DTS_TEXTURE7)
        return S_OK;
    return D3DDDIERR_NOTAVAILABLE;
}

static HRESULT APIENTRY G7UmdSetMaterial(HANDLE hDevice, CONST D3DDDIARG_SETMATERIAL *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    umd_edit_state(dev)->material = *pData;
    return S_OK;
}
#else
static HRESULT APIENTRY G7UmdSetVertexShaderFunc(HANDLE hDevice, HANDLE hShader) {
    if (!umd_get_device(hDevice))
        return E_INVALIDARG;
    /* No programmable vertex shaders supported (VS 0.0). */
    return hShader ? D3DDDIERR_INVALIDHANDLE : S_OK;
}
#endif

static HRESULT APIENTRY G7UmdCreatePixelShader(HANDLE hDevice,
        D3DDDIARG_CREATEPIXELSHADER *data, CONST UINT *code) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !data || !code || !data->CodeSize || data->CodeSize % sizeof(UINT))
        return E_INVALIDARG;
#ifndef G7_LAB_PS20
    return D3DDDIERR_NOTAVAILABLE;
#else
    if (data->CodeSize > UMD_PS_MAX_WORDS * sizeof(UINT))
        return D3DDDIERR_NOTAVAILABLE;
    G7_PIXEL_SHADER *ps = umd_alloc(sizeof(*ps) + data->CodeSize);
    if (!ps)
        return E_OUTOFMEMORY;
    ps->words = data->CodeSize / sizeof(UINT);
    umd_copy(ps->code, code, data->CodeSize);
    if (!umd_ps_validate(ps->code, ps->words)) {
        umd_free(ps);
        return D3DDDIERR_NOTAVAILABLE;
    }
    ps->next = dev->shaders;
    dev->shaders = ps;
    data->ShaderHandle = (HANDLE)ps;
    return S_OK;
#endif
}

static HRESULT APIENTRY G7UmdSetPixelShader(HANDLE hDevice, HANDLE handle) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    G7_PIXEL_SHADER *ps = dev->shaders;
    while (ps && ps != handle)
        ps = ps->next;
    if (handle && !ps)
        return D3DDDIERR_INVALIDHANDLE;
    umd_edit_state(dev)->ps = ps;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetPixelShaderConst(HANDLE hDevice,
        CONST D3DDDIARG_SETPIXELSHADERCONST *data, CONST FLOAT *values) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !data || !values || data->Register >= 32u || data->Count > 32u - data->Register)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    umd_copy(st->ps_constants[data->Register], values, data->Count * sizeof(st->ps_constants[0]));
    return S_OK;
}

static HRESULT APIENTRY G7UmdDeletePixelShader(HANDLE hDevice, HANDLE handle) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    G7_PIXEL_SHADER **pp = &dev->shaders;
    while (*pp && *pp != handle)
        pp = &(*pp)->next;
    if (!*pp)
        return D3DDDIERR_INVALIDHANDLE;
    G7_PIXEL_SHADER *ps = *pp;
    *pp = ps->next;
    if (dev->state.ps == ps)
        dev->state.ps = NULL;
    for (G7_STATEBLOCK *sb = dev->stateblocks; sb; sb = sb->next)
        if (sb->state.ps == ps)
            sb->state.ps = NULL;
    umd_free(ps);
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetStreamSource(HANDLE hDevice,
                                             CONST D3DDDIARG_SETSTREAMSOURCE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || pData->Stream >= G7_MAX_STREAMS)
        return E_INVALIDARG;

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    G7_STREAM_STATE *ss = &st->streams[pData->Stream];

    if (!pData->hVertexBuffer) {
        ss->vb = NULL;
        ss->um_ptr = NULL;
        ss->offset = 0u;
        ss->stride = 0u;
        ss->is_um = FALSE;
        return S_OK;
    }

    G7_RESOURCE *vb = umd_find_resource(dev, pData->hVertexBuffer);
    if (!vb || !vb->is_linear_buffer)
        return D3DDDIERR_INVALIDHANDLE;

    ss->vb = vb;
    ss->um_ptr = NULL;
    ss->offset = pData->Offset;
    ss->stride = pData->Stride;
    ss->is_um = FALSE;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetStreamSourceUm(HANDLE hDevice,
                                               CONST D3DDDIARG_SETSTREAMSOURCEUM *pData,
                                               CONST VOID *pUMBuffer) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || pData->Stream >= G7_MAX_STREAMS)
        return E_INVALIDARG;

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    G7_STREAM_STATE *ss = &st->streams[pData->Stream];
    ss->vb = NULL;
    ss->um_ptr = pUMBuffer;
    ss->offset = 0u;
    ss->stride = pData->Stride;
    ss->is_um = TRUE;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetStreamSourceFreq(HANDLE hDevice,
                                                 CONST D3DDDIARG_SETSTREAMSOURCEFREQ *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || pData->Stream >= G7_MAX_STREAMS)
        return E_INVALIDARG;
    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    st->streams[pData->Stream].freq = pData->Divider;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetIndices(HANDLE hDevice, CONST D3DDDIARG_SETINDICES *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    if (!pData->hIndexBuffer) {
        st->indices.ib = NULL;
        st->indices.um_ptr = NULL;
        st->indices.stride = 0u;
        st->indices.is_um = FALSE;
        return S_OK;
    }

    G7_RESOURCE *ib = umd_find_resource(dev, pData->hIndexBuffer);
    if (!ib || !ib->is_linear_buffer)
        return D3DDDIERR_INVALIDHANDLE;
    if (pData->Stride != 2u && pData->Stride != 4u)
        return E_INVALIDARG;

    st->indices.ib = ib;
    st->indices.um_ptr = NULL;
    st->indices.stride = pData->Stride;
    st->indices.is_um = FALSE;
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetIndicesUm(HANDLE hDevice, UINT IndexSize, CONST VOID *pUMBuffer) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (pUMBuffer && IndexSize != 2u && IndexSize != 4u)
        return E_INVALIDARG;

    G7_PIPELINE_STATE *st = umd_edit_state(dev);
    st->indices.ib = NULL;
    st->indices.um_ptr = pUMBuffer;
    st->indices.stride = IndexSize;
    st->indices.is_um = TRUE;
    return S_OK;
}

/* ---- Software Rasterizer ---- */

typedef struct {
    FLOAT x, y, z, rhw;
    FLOAT r, g, b, a;
    FLOAT u, v, fog;
    FLOAT u1, v1;
#ifdef G7_LAB_PS20
    FLOAT   clip_x, clip_y, clip_z, clip_w;
#endif
} G7_SW_VERT;

typedef struct {
    BOOLEAN has_pos;
    UINT    pos_stream, pos_offset;
    UCHAR   pos_type;

    BOOLEAN has_color;
    UINT    color_stream, color_offset;
    UCHAR   color_type;

    BOOLEAN has_fog;
    UINT    fog_stream, fog_offset;
    struct {
        BOOLEAN present;
        UINT stream, offset;
        UCHAR type;
    } tex[G7_TEXTURE_INPUTS];
#ifdef G7_LAB_PS20
    BOOLEAN is_clip_space;
    BOOLEAN use_vs;
    struct {
        BOOLEAN present;
        UINT    stream;
        UINT    offset;
        UCHAR   type;
    } vs_in[G7_MAX_VS_INPUTS];
    BOOLEAN defer_sm2;
#endif
} G7_VLAYOUT;

#ifdef G7_LAB_PS20
static BOOLEAN umd_build_fvf_elems(UINT fvf, G7_VDECL_ELEM out[G7_MAX_VDECL_ELEMENTS],
                                   UINT *out_count) {
    UINT pos_mode = fvf & D3DFVF_POSITION_MASK;
    UINT count = 0u;
    UINT off = 0u;

    if (pos_mode == D3DFVF_XYZRHW) {
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0u, 0u };
        off += 16u;
    } else if (pos_mode == D3DFVF_XYZ) {
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0u, 0u };
        off += 12u;
    } else if (pos_mode == D3DFVF_XYZW) {
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0u, 0u };
        off += 16u;
    } else {
        return FALSE;
    }

    if (fvf & D3DFVF_NORMAL) {
        if (count >= G7_MAX_VDECL_ELEMENTS) return FALSE;
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0u, 0u };
        off += 12u;
    }
    if (fvf & D3DFVF_PSIZE) {
        if (count >= G7_MAX_VDECL_ELEMENTS) return FALSE;
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0u, 0u };
        off += 4u;
    }
    if (fvf & D3DFVF_DIFFUSE) {
        if (count >= G7_MAX_VDECL_ELEMENTS) return FALSE;
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0u, 0u };
        off += 4u;
    }
    if (fvf & D3DFVF_SPECULAR) {
        if (count >= G7_MAX_VDECL_ELEMENTS) return FALSE;
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1u, 0u };
        off += 4u;
    }
    if (fvf & G7_D3DFVF_FOG) {
        if (count >= G7_MAX_VDECL_ELEMENTS) return FALSE;
        out[count++] = (G7_VDECL_ELEM){ 0u, off, D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_FOG, 0u, 0u };
        off += 4u;
    }

    UINT tex_cnt = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    if (tex_cnt > 8u)
        return FALSE;
    for (UINT i = 0u; i < tex_cnt; i++) {
        if (count >= G7_MAX_VDECL_ELEMENTS) return FALSE;
        UINT fmt = (fvf >> (16u + 2u * i)) & 3u;
        UCHAR dt = (fmt == D3DFVF_TEXTUREFORMAT1) ? D3DDECLTYPE_FLOAT1 :
                   (fmt == D3DFVF_TEXTUREFORMAT3) ? D3DDECLTYPE_FLOAT3 :
                   (fmt == D3DFVF_TEXTUREFORMAT4) ? D3DDECLTYPE_FLOAT4 :
                                                    D3DDECLTYPE_FLOAT2;
        out[count++] = (G7_VDECL_ELEM){ 0u, off, dt, D3DDECLUSAGE_TEXCOORD, (UCHAR)i, 0u };
        off += (1u + (UINT)(dt - D3DDECLTYPE_FLOAT1)) * sizeof(FLOAT);
    }

    *out_count = count;
    return TRUE;
}
#endif

static BOOLEAN umd_resolve_vlayout(const G7_PIPELINE_STATE *st, G7_VLAYOUT *out) {
    umd_zero(out, sizeof(*out));
#ifdef G7_LAB_PS20
    if (st->vs) {
        G7_VDECL_ELEM fvf_elems[G7_MAX_VDECL_ELEMENTS];
        const G7_VDECL_ELEM *elems = NULL;
        UINT elem_count = 0u;
        if (st->vdecl) {
            elems = st->vdecl->elems;
            elem_count = st->vdecl->count;
        } else if (st->use_fvf) {
            if (!umd_build_fvf_elems(st->fvf, fvf_elems, &elem_count))
                return FALSE;
            elems = fvf_elems;
        } else {
            return FALSE;
        }

        const G7_VERTEX_SHADER *vs = st->vs;
        out->use_vs = TRUE;
        out->is_clip_space = TRUE;
        for (UINT r = 0u; r < G7_MAX_VS_INPUTS; r++) {
            if (!vs->dcls[r].present)
                continue;
            for (UINT i = 0u; i < elem_count; i++) {
                if (elems[i].usage == vs->dcls[r].usage &&
                    elems[i].usage_index == vs->dcls[r].usage_index) {
                    out->vs_in[r].present = TRUE;
                    out->vs_in[r].stream = elems[i].stream;
                    out->vs_in[r].offset = elems[i].offset;
                    out->vs_in[r].type = elems[i].type;
                    break;
                }
            }
        }
        return TRUE;
    }
#endif
    if (st->vdecl) {
        const G7_VDECL *vd = st->vdecl;
#ifdef G7_LAB_PS20
        BOOLEAN has_post = FALSE;
#endif
        for (UINT i = 0u; i < vd->count; i++) {
            const G7_VDECL_ELEM *e = &vd->elems[i];
            if (e->usage == D3DDECLUSAGE_POSITIONT && e->usage_index == 0u) {
                if (e->type != D3DDECLTYPE_FLOAT4 && e->type != D3DDECLTYPE_FLOAT3 &&
                    e->type != D3DDECLTYPE_FLOAT2)
                    return FALSE;
                out->has_pos = TRUE;
                out->pos_stream = e->stream;
                out->pos_offset = e->offset;
                out->pos_type = e->type;
#ifdef G7_LAB_PS20
                has_post = TRUE;
                out->is_clip_space = FALSE;
#endif
#ifdef G7_LAB_PS20
            } else if (!has_post && e->usage == D3DDECLUSAGE_POSITION && e->usage_index == 0u) {
                if (e->type != D3DDECLTYPE_FLOAT4 && e->type != D3DDECLTYPE_FLOAT3 &&
                    e->type != D3DDECLTYPE_FLOAT2)
                    return FALSE;
                out->has_pos = TRUE;
                out->pos_stream = e->stream;
                out->pos_offset = e->offset;
                out->pos_type = e->type;
                out->is_clip_space = TRUE;
#endif
            } else if (e->usage == D3DDECLUSAGE_COLOR && e->usage_index == 0u) {
                if (e->type == D3DDECLTYPE_D3DCOLOR || e->type == D3DDECLTYPE_FLOAT4 ||
                    e->type == D3DDECLTYPE_FLOAT3) {
                    out->has_color = TRUE;
                    out->color_stream = e->stream;
                    out->color_offset = e->offset;
                    out->color_type = e->type;
                }
            } else if (e->usage == D3DDECLUSAGE_FOG && e->usage_index == 0u) {
                if (e->type != D3DDECLTYPE_FLOAT1)
                    return FALSE;
                out->has_fog = TRUE;
                out->fog_stream = e->stream;
                out->fog_offset = e->offset;
            } else if (e->usage == D3DDECLUSAGE_TEXCOORD && e->usage_index < G7_TEXTURE_INPUTS) {
                if (e->type == D3DDECLTYPE_FLOAT2 || e->type == D3DDECLTYPE_FLOAT3 ||
                    e->type == D3DDECLTYPE_FLOAT4 || e->type == D3DDECLTYPE_FLOAT1) {
                    UINT ti = e->usage_index;
                    if (out->tex[ti].present) return FALSE;
                    out->tex[ti].present = TRUE;
                    out->tex[ti].stream = e->stream;
                    out->tex[ti].offset = e->offset;
                    out->tex[ti].type = e->type;
                }
            }
        }
        return out->has_pos;
    }

    if (st->use_fvf) {
        UINT pos_mode = st->fvf & D3DFVF_POSITION_MASK;
        UINT off = 0u;
        if (pos_mode == D3DFVF_XYZRHW) {
            out->has_pos = TRUE;
            out->pos_stream = 0u;
            out->pos_offset = 0u;
            out->pos_type = D3DDECLTYPE_FLOAT4;
            off = 16u;
#ifdef G7_LAB_PS20
        } else if (pos_mode == D3DFVF_XYZ) {
            out->has_pos = TRUE;
            out->pos_stream = 0u;
            out->pos_offset = 0u;
            out->pos_type = D3DDECLTYPE_FLOAT3;
            out->is_clip_space = TRUE;
            off = 12u;
        } else if (pos_mode == D3DFVF_XYZW) {
            out->has_pos = TRUE;
            out->pos_stream = 0u;
            out->pos_offset = 0u;
            out->pos_type = D3DDECLTYPE_FLOAT4;
            out->is_clip_space = TRUE;
            off = 16u;
#endif
        } else {
            return FALSE;
        }
        if (st->fvf & D3DFVF_NORMAL)
            off += 12u;
        if (st->fvf & D3DFVF_PSIZE)
            off += 4u;
        if (st->fvf & D3DFVF_DIFFUSE) {
            out->has_color = TRUE;
            out->color_stream = 0u;
            out->color_offset = off;
            out->color_type = D3DDECLTYPE_D3DCOLOR;
            off += 4u;
        }
        if (st->fvf & D3DFVF_SPECULAR)
            off += 4u;
        if (st->fvf & G7_D3DFVF_FOG) {
            out->has_fog = TRUE;
            out->fog_stream = 0u;
            out->fog_offset = off;
            off += sizeof(FLOAT);
        }
        UINT tex_cnt = (st->fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
        for (UINT i = 0; i < tex_cnt && i < G7_TEXTURE_INPUTS; ++i) {
            UINT fmt = (st->fvf >> (16u + 2u * i)) & 3u;
            out->tex[i].present = TRUE;
            out->tex[i].offset = off;
            out->tex[i].type = (fmt == D3DFVF_TEXTUREFORMAT1) ? D3DDECLTYPE_FLOAT1 :
                               (fmt == D3DFVF_TEXTUREFORMAT3) ? D3DDECLTYPE_FLOAT3 :
                               (fmt == D3DFVF_TEXTUREFORMAT4) ? D3DDECLTYPE_FLOAT4 :
                                                                D3DDECLTYPE_FLOAT2;
            off += (1u + out->tex[i].type - D3DDECLTYPE_FLOAT1) * sizeof(FLOAT);
        }
        return TRUE;
    }

    return FALSE;
}

static UINT umd_decl_type_size(UCHAR type) {
    switch (type) {
    case D3DDECLTYPE_FLOAT1:   return 4u;
    case D3DDECLTYPE_FLOAT2:   return 8u;
    case D3DDECLTYPE_FLOAT3:   return 12u;
    case D3DDECLTYPE_FLOAT4:   return 16u;
    case D3DDECLTYPE_D3DCOLOR: return 4u;
#ifdef G7_LAB_PS20
    case D3DDECLTYPE_SHORT2:   return 4u;
    case D3DDECLTYPE_SHORT4:   return 8u;
#endif
    default:                   return 0u;
    }
}

static BOOLEAN umd_stream_ptr(const G7_PIPELINE_STATE *st, UINT stream_idx,
                              INT64 byte_offset, UINT needed_bytes, const UINT8 **out_ptr) {
    if (stream_idx >= G7_MAX_STREAMS || byte_offset < 0)
        return FALSE;
    const G7_STREAM_STATE *ss = &st->streams[stream_idx];
    if (ss->is_um) {
        if (!ss->um_ptr)
            return FALSE;
        *out_ptr = (const UINT8 *)ss->um_ptr + (SIZE_T)byte_offset;
        return TRUE;
    }
    if (!ss->vb || !ss->vb->subs[0].sys_ptr)
        return FALSE;
    UINT64 total = (UINT64)ss->offset + (UINT64)byte_offset;
    if (total > (UINT64)ss->vb->subs[0].byte_size ||
        (UINT64)needed_bytes > (UINT64)ss->vb->subs[0].byte_size - total)
        return FALSE;
    *out_ptr = (const UINT8 *)ss->vb->subs[0].sys_ptr + (SIZE_T)total;
    return TRUE;
}

#ifdef G7_LAB_PS20
static BOOLEAN umd_fetch_elem_float4(const G7_PIPELINE_STATE *st, UINT stream_idx,
                                     UINT elem_offset, UCHAR type,
                                     INT64 base_stream0_bytes, INT64 vert_idx,
                                     FLOAT out[4]) {
    UINT stride = (stream_idx < G7_MAX_STREAMS) ? st->streams[stream_idx].stride : 0u;
    UINT sz = umd_decl_type_size(type);
    if (stride == 0u || sz == 0u)
        return FALSE;
    INT64 boff = (stream_idx == 0u ? base_stream0_bytes : 0) +
                 vert_idx * (INT64)stride + (INT64)elem_offset;
    const UINT8 *p = NULL;
    if (!umd_stream_ptr(st, stream_idx, boff, sz, &p))
        return FALSE;

    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    switch (type) {
    case D3DDECLTYPE_FLOAT1:
    case D3DDECLTYPE_FLOAT2:
    case D3DDECLTYPE_FLOAT3:
    case D3DDECLTYPE_FLOAT4:
        umd_copy(out, p, sz);
        return TRUE;
    case D3DDECLTYPE_D3DCOLOR: {
        UINT32 argb = 0u;
        umd_copy(&argb, p, 4u);
        out[0] = (FLOAT)((argb >> 16u) & 0xFFu) * (1.0f / 255.0f);
        out[1] = (FLOAT)((argb >>  8u) & 0xFFu) * (1.0f / 255.0f);
        out[2] = (FLOAT)( argb         & 0xFFu) * (1.0f / 255.0f);
        out[3] = (FLOAT)((argb >> 24u) & 0xFFu) * (1.0f / 255.0f);
        return TRUE;
    }
    case D3DDECLTYPE_SHORT2: {
        INT16 s[2] = { 0, 0 };
        umd_copy(s, p, 4u);
        out[0] = (FLOAT)s[0];
        out[1] = (FLOAT)s[1];
        return TRUE;
    }
    case D3DDECLTYPE_SHORT4: {
        INT16 s[4] = { 0, 0, 0, 0 };
        umd_copy(s, p, 8u);
        out[0] = (FLOAT)s[0];
        out[1] = (FLOAT)s[1];
        out[2] = (FLOAT)s[2];
        out[3] = (FLOAT)s[3];
        return TRUE;
    }
    default:
        return FALSE;
    }
}
#endif

static FLOAT umd_clamp01(FLOAT v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static UINT32 umd_f_to_u8(FLOAT v) {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 255u;
    return (UINT32)(v * 255.0f + 0.5f);
}

static BOOLEAN umd_fetch_vertex(const G7_PIPELINE_STATE *st, const G7_VLAYOUT *vl,
                                INT64 base_stream0_bytes, INT64 vert_idx, G7_SW_VERT *out) {
    umd_zero(out, sizeof(*out));
    out->rhw = 1.0f;
    out->r = 1.0f;
    out->g = 1.0f;
    out->b = 1.0f;
    out->a = 1.0f;
    out->fog = 1.0f;

#ifdef G7_LAB_PS20
    if (vl->use_vs) {
        if (!st->vs)
            return FALSE;
        FLOAT vs_in[G7_MAX_VS_INPUTS][4];
        for (UINT r = 0u; r < G7_MAX_VS_INPUTS; r++) {
            vs_in[r][0] = 0.0f;
            vs_in[r][1] = 0.0f;
            vs_in[r][2] = 0.0f;
            vs_in[r][3] = 1.0f;
            if (vl->vs_in[r].present) {
                if (!umd_fetch_elem_float4(st, vl->vs_in[r].stream, vl->vs_in[r].offset,
                                           vl->vs_in[r].type, base_stream0_bytes, vert_idx,
                                           vs_in[r]))
                    return FALSE;
            }
        }

        /* For a lowered pair, retain the actual v0 and v1 register values.
         * Let the GPU perform the MUL. The fallback consumes this same
         * snapshot if hardware submission fails, without rereading streams. */
        if (vl->defer_sm2) {
            out->clip_x = vs_in[0][0];
            out->clip_y = vs_in[0][1];
            out->clip_z = vs_in[0][2];
            out->clip_w = vs_in[0][3];
            out->r = vs_in[1][0];
            out->g = vs_in[1][1];
            out->b = vs_in[1][2];
            out->a = vs_in[1][3];
            return TRUE;
        }
        G7_VS_OUT vs_out;
        if (!umd_vs_execute(st->vs, st->vs_constants, st->vs_bool, vs_in, &vs_out))
            return FALSE;

        out->clip_x = vs_out.pos[0];
        out->clip_y = vs_out.pos[1];
        out->clip_z = vs_out.pos[2];
        out->clip_w = vs_out.pos[3];
        out->r = umd_clamp01(vs_out.color[0]);
        out->g = umd_clamp01(vs_out.color[1]);
        out->b = umd_clamp01(vs_out.color[2]);
        out->a = umd_clamp01(vs_out.color[3]);
        out->u = vs_out.tex0[0];
        out->v = vs_out.tex0[1];
        out->u1 = vs_out.tex1[0];
        out->v1 = vs_out.tex1[1];
        out->fog = umd_clamp01(vs_out.fog);
        return TRUE;
    }
#endif

    /* PositionT (screen space) or untransformed fixed-function POSITION (clip space under PS20). */
    {
        UINT s = vl->pos_stream;
        UINT stride = st->streams[s].stride;
        if (stride == 0u)
            return FALSE;
        INT64 boff = (s == 0u ? base_stream0_bytes : 0) + vert_idx * (INT64)stride +
                     (INT64)vl->pos_offset;
        const UINT8 *p = NULL;
        if (!umd_stream_ptr(st, s, boff, umd_decl_type_size(vl->pos_type), &p))
            return FALSE;
        FLOAT tmp[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        umd_copy(tmp, p, umd_decl_type_size(vl->pos_type));
#ifdef G7_LAB_PS20
        if (vl->is_clip_space) {
            FLOAT wpos[4], vpos[4], cpos[4];
            umd_vec4_mul_matrix(tmp, &st->world, wpos);
            umd_vec4_mul_matrix(wpos, &st->view, vpos);
            umd_vec4_mul_matrix(vpos, &st->proj, cpos);
            out->clip_x = cpos[0];
            out->clip_y = cpos[1];
            out->clip_z = cpos[2];
            out->clip_w = cpos[3];
        } else
#endif
        {
            out->x = tmp[0];
            out->y = tmp[1];
            out->z = tmp[2];
            out->rhw = (vl->pos_type == D3DDECLTYPE_FLOAT4 && tmp[3] != 0.0f) ? tmp[3] : 1.0f;
        }
    }

    /* Diffuse color */
    if (vl->has_color) {
        UINT s = vl->color_stream;
        UINT stride = st->streams[s].stride;
        if (stride == 0u)
            return FALSE;
        INT64 boff = (s == 0u ? base_stream0_bytes : 0) + vert_idx * (INT64)stride +
                     (INT64)vl->color_offset;
        const UINT8 *p = NULL;
        if (!umd_stream_ptr(st, s, boff, umd_decl_type_size(vl->color_type), &p))
            return FALSE;
        if (vl->color_type == D3DDECLTYPE_D3DCOLOR) {
            UINT32 argb = 0u;
            umd_copy(&argb, p, 4u);
            out->a = (FLOAT)((argb >> 24u) & 0xFFu) * (1.0f / 255.0f);
            out->r = (FLOAT)((argb >> 16u) & 0xFFu) * (1.0f / 255.0f);
            out->g = (FLOAT)((argb >> 8u) & 0xFFu) * (1.0f / 255.0f);
            out->b = (FLOAT)(argb & 0xFFu) * (1.0f / 255.0f);
        } else {
            FLOAT c[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            umd_copy(c, p, umd_decl_type_size(vl->color_type));
            out->r = umd_clamp01(c[0]);
            out->g = umd_clamp01(c[1]);
            out->b = umd_clamp01(c[2]);
            out->a = umd_clamp01(c[3]);
        }
    }

    if (vl->has_fog) {
        UINT s = vl->fog_stream;
        UINT stride = st->streams[s].stride;
        INT64 boff = (s == 0u ? base_stream0_bytes : 0) +
                     vert_idx * (INT64)stride + vl->fog_offset;
        const UINT8 *p = NULL;
        if (!stride || !umd_stream_ptr(st, s, boff, sizeof(FLOAT), &p))
            return FALSE;
        umd_copy(&out->fog, p, sizeof(FLOAT));
        out->fog = umd_clamp01(out->fog);
    }

    for (UINT i = 0; i < G7_TEXTURE_INPUTS; ++i) {
        if (!vl->tex[i].present) continue;
        UINT s = vl->tex[i].stream;
        UINT stride = st->streams[s].stride;
        if (stride == 0u)
            return FALSE;
        INT64 boff = (s == 0u ? base_stream0_bytes : 0) + vert_idx * (INT64)stride +
                     (INT64)vl->tex[i].offset;
        const UINT8 *p = NULL;
        if (!umd_stream_ptr(st, s, boff, umd_decl_type_size(vl->tex[i].type), &p))
            return FALSE;
        FLOAT t[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        umd_copy(t, p, umd_decl_type_size(vl->tex[i].type));
        if (i) { out->u1 = t[0]; out->v1 = t[1]; }
        else { out->u = t[0]; out->v = t[1]; }
    }

    return TRUE;
}

typedef struct {
    const UINT8 *tex_ptr;
    UINT    tex_pitch;
    UINT    tex_width;
    UINT    tex_height;
    BOOLEAN tex_is_xrgb;
    UINT stage;
} G7_TEX_VIEW;

typedef struct {
    UINT8  *rt_ptr;
    UINT    rt_pitch;
    UINT    rt_width;
    UINT    rt_height;
    BOOLEAN rt_is_xrgb;
    RECT    clip;

    G7_TEX_VIEW tex[G7_TEXTURE_INPUTS];
    BOOLEAN textured;
#ifdef G7_LAB_PS20
    UINT8       *ds_ptr;
    UINT         ds_pitch;
    UINT         ds_width;
    UINT         ds_height;
    D3DDDIFORMAT ds_format;
    BOOLEAN      ds_has_stencil;
    BOOLEAN      use_z;
    BOOLEAN      use_stencil;
    UINT         sm2_program;
    FLOAT        sm2_bias[4];
#endif
} G7_RASTER_CTX;

static UINT32 umd_pack_color(FLOAT r, FLOAT g, FLOAT b, FLOAT a) {
    return (umd_f_to_u8(a) << 24u) | (umd_f_to_u8(r) << 16u) |
           (umd_f_to_u8(g) << 8u) | umd_f_to_u8(b);
}

static INT umd_floor_to_int(FLOAT x) {
    INT i = (INT)x;
    return ((FLOAT)i > x) ? (i - 1) : i;
}

#ifndef G7_LAB_PS20
static UINT32 umd_sample_tex(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                              FLOAT u, FLOAT v) {
    if (!rc->tex_ptr || rc->tex_width == 0u || rc->tex_height == 0u)
        return 0xFFFFFFFFu;

    UINT addr_u = st->tss[rc->stage][D3DDDITSS_ADDRESSU];
    UINT addr_v = st->tss[rc->stage][D3DDDITSS_ADDRESSV];
    UINT32 border = st->tss[rc->stage][D3DDDITSS_BORDERCOLOR];

    FLOAT coords[2] = { u, v };
    UINT addrs[2] = { addr_u, addr_v };
    UINT dims[2] = { rc->tex_width, rc->tex_height };
    UINT idx[2] = { 0u, 0u };

    for (UINT axis = 0u; axis < 2u; axis++) {
        FLOAT c = coords[axis];
        UINT a = addrs[axis];
        /* Non-finite shader coordinates must never reach integer indexing. */
        if (!(c >= -16777216.0f && c <= 16777216.0f))
            return border;
        if (a == D3DTADDRESS_BORDER) {
            if (c < 0.0f || c > 1.0f)
                return border;
        } else if (a == D3DTADDRESS_CLAMP) {
            c = umd_clamp01(c);
        } else if (a == D3DTADDRESS_MIRROR) {
            INT fl = umd_floor_to_int(c);
            FLOAT frac = c - (FLOAT)fl;
            c = (fl & 1) ? (1.0f - frac) : frac;
        } else {
            /* Default: D3DTADDRESS_WRAP */
            INT fl = umd_floor_to_int(c);
            c = c - (FLOAT)fl;
        }
        INT p = umd_floor_to_int(c * (FLOAT)dims[axis]);
        if (p < 0) p = 0;
        if ((UINT)p >= dims[axis]) p = (INT)(dims[axis] - 1u);
        idx[axis] = (UINT)p;
    }

    const UINT32 *row = (const UINT32 *)(rc->tex_ptr + (SIZE_T)idx[1] * (SIZE_T)rc->tex_pitch);
    UINT32 px = row[idx[0]];
    if (rc->tex_is_xrgb)
        px |= 0xFF000000u;
    return px;
}
#else
/* ---- PS20=1 2D XRGB/ARGB Texture Sampler (Point + Bilinear, Min vs Mag) ----
 *
 * Failure modes & invariants:
 * - Default package stability: gated strictly under G7_LAB_PS20.
 * - Texel center offset: bilinear maps x = u * W - 0.5, y = v * H - 0.5 so
 *   texel centers (i + 0.5) / W hit exact integer i with zero blur.
 * - Edge addressing: resolves U and V independently (INDEPENDENTUV) across
 *   WRAP, MIRROR, CLAMP, and BORDER. BORDER evaluates per-tap membership so
 *   (-0.5/W, +0.5/W) and (1 - 0.5/W, 1 + 0.5/W) blend smoothly with BORDERCOLOR;
 *   WRAP wraps tap indices modulo dim; MIRROR reflects across integer edges;
 *   CLAMP clamps tap indices to [0, dim - 1]. All modes handle dim == 1 and NPOT.
 * - Invalid coordinates: NaN / +/-Inf never reach integer casts and fall back
 *   to BORDERCOLOR; large finite values are clamped (CLAMP), marked border
 *   (BORDER), or folded cleanly without INT overflow (WRAP/MIRROR).
 * - Format alpha: X8R8G8B8 forces fetched texel alpha to 0xFF before blending;
 *   A8R8G8B8 interpolates alpha bilinearly; BORDERCOLOR keeps its ARGB alpha.
 * - Min vs Mag: when MINFILTER != MAGFILTER, compares isotropic squared scale
 *   rho^2 = max(|d(uW,vH)/dx|^2, |d(uW,vH)/dy|^2) against 2^(-2*bias) * (1+1e-6),
 *   combining D3DDDITSS_MIPMAPLODBIAS and texldb coord.w bias; exact 1:1 maps
 *   to MAG. Zero derivative overhead when MINFILTER == MAGFILTER.
 */

typedef struct {
    FLOAT   du_dx;
    FLOAT   dv_dx;
    FLOAT   du_dy;
    FLOAT   dv_dy;
    BOOLEAN valid;
    FLOAT u1, v1, du1_dx, dv1_dx, du1_dy, dv1_dy;
} G7_TEX_DERIV;

static BOOLEAN umd_is_finite_f(FLOAT x) {
    return ((umd_ps_f2u(x) & 0x7F800000u) != 0x7F800000u) ? TRUE : FALSE;
}

static BOOLEAN umd_is_finite_d(double x) {
    return ((umd_ps_d2u(x) & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL) ? TRUE : FALSE;
}

static void umd_unpack_argb(UINT32 px, FLOAT out[4]) {
    out[0] = (FLOAT)((px >> 16u) & 0xFFu) * (1.0f / 255.0f);
    out[1] = (FLOAT)((px >>  8u) & 0xFFu) * (1.0f / 255.0f);
    out[2] = (FLOAT)( px         & 0xFFu) * (1.0f / 255.0f);
    out[3] = (FLOAT)((px >> 24u) & 0xFFu) * (1.0f / 255.0f);
}

static UINT32 umd_fetch_texel(const G7_TEX_VIEW *rc, UINT x, UINT y,
                              BOOLEAN is_border, UINT32 border) {
    if (is_border)
        return border;
    const UINT32 *row = (const UINT32 *)(rc->tex_ptr + (SIZE_T)y * (SIZE_T)rc->tex_pitch);
    UINT32 px = row[x];
    if (rc->tex_is_xrgb)
        px |= 0xFF000000u;
    return px;
}

static BOOLEAN umd_tex_axis_point(FLOAT c, UINT addr, UINT dim,
                                  UINT *out_idx, BOOLEAN *out_border) {
    if (!umd_is_finite_f(c)) {
        *out_idx = 0u;
        *out_border = TRUE;
        return FALSE;
    }
    *out_border = FALSE;
    if (addr == D3DTADDRESS_BORDER) {
        if (c < 0.0f || c > 1.0f) {
            *out_idx = 0u;
            *out_border = TRUE;
            return TRUE;
        }
    } else if (addr == D3DTADDRESS_CLAMP) {
        c = umd_clamp01(c);
    } else if (addr == D3DTADDRESS_MIRROR) {
        if (c >= 16777216.0f || c <= -16777216.0f) {
            c = 0.0f;
        } else {
            INT fl = umd_floor_to_int(c);
            FLOAT frac = c - (FLOAT)fl;
            c = (fl & 1) ? (1.0f - frac) : frac;
        }
    } else {
        /* Default: D3DTADDRESS_WRAP */
        if (c >= 16777216.0f || c <= -16777216.0f) {
            c = 0.0f;
        } else {
            INT fl = umd_floor_to_int(c);
            c = c - (FLOAT)fl;
        }
    }
    INT p = umd_floor_to_int(c * (FLOAT)dim);
    if (p < 0)
        p = 0;
    if ((UINT)p >= dim)
        p = (INT)(dim - 1u);
    *out_idx = (UINT)p;
    return TRUE;
}

static BOOLEAN umd_tex_axis_linear(FLOAT c, UINT addr, UINT dim,
                                   UINT *out_i0, UINT *out_i1,
                                   BOOLEAN *out_b0, BOOLEAN *out_b1,
                                   FLOAT *out_frac) {
    if (!umd_is_finite_f(c)) {
        *out_i0 = 0u;
        *out_i1 = 0u;
        *out_b0 = TRUE;
        *out_b1 = TRUE;
        *out_frac = 0.0f;
        return FALSE;
    }

    *out_b0 = FALSE;
    *out_b1 = FALSE;

    if (addr == D3DTADDRESS_BORDER) {
        if (c <= -1.0f || c >= 2.0f) {
            *out_i0 = 0u;
            *out_i1 = 0u;
            *out_b0 = TRUE;
            *out_b1 = TRUE;
            *out_frac = 0.0f;
            return TRUE;
        }
        double x = (double)c * (double)dim - 0.5;
        INT t0 = (INT)x;
        if ((double)t0 > x)
            t0 -= 1;
        INT t1 = t0 + 1;
        FLOAT f = (FLOAT)(x - (double)t0);
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;

        if (t0 < 0 || (UINT)t0 >= dim) {
            *out_b0 = TRUE;
            *out_i0 = 0u;
        } else {
            *out_i0 = (UINT)t0;
        }
        if (t1 < 0 || (UINT)t1 >= dim) {
            *out_b1 = TRUE;
            *out_i1 = 0u;
        } else {
            *out_i1 = (UINT)t1;
        }
        *out_frac = f;
        return TRUE;
    }

    if (addr == D3DTADDRESS_CLAMP || addr == D3DTADDRESS_MIRROR) {
        double u;
        if (addr == D3DTADDRESS_CLAMP) {
            u = (double)umd_clamp01(c);
        } else {
            if (c >= 16777216.0f || c <= -16777216.0f) {
                u = 0.0;
            } else {
                INT fl = umd_floor_to_int(c);
                double fr = (double)c - (double)fl;
                if (fr < 0.0) fr = 0.0;
                if (fr > 1.0) fr = 1.0;
                u = (fl & 1) ? (1.0 - fr) : fr;
            }
        }
        double x = u * (double)dim - 0.5;
        INT t0 = (INT)x;
        if ((double)t0 > x)
            t0 -= 1;
        INT t1 = t0 + 1;
        FLOAT f = (FLOAT)(x - (double)t0);
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;

        if (t0 < 0) t0 = 0;
        if ((UINT)t0 >= dim) t0 = (INT)(dim - 1u);
        if (t1 < 0) t1 = 0;
        if ((UINT)t1 >= dim) t1 = (INT)(dim - 1u);

        *out_i0 = (UINT)t0;
        *out_i1 = (UINT)t1;
        *out_frac = f;
        return TRUE;
    }

    /* Default: D3DTADDRESS_WRAP */
    {
        double u;
        if (c >= 16777216.0f || c <= -16777216.0f) {
            u = 0.0;
        } else {
            INT fl = umd_floor_to_int(c);
            u = (double)c - (double)fl;
            if (u < 0.0) u = 0.0;
            if (u >= 1.0) u = 0.0;
        }
        double x = u * (double)dim - 0.5;
        INT t0 = (INT)x;
        if ((double)t0 > x)
            t0 -= 1;
        INT t1 = t0 + 1;
        FLOAT f = (FLOAT)(x - (double)t0);
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;

        INT w = (INT)dim;
        t0 %= w;
        if (t0 < 0) t0 += w;
        t1 %= w;
        if (t1 < 0) t1 += w;

        *out_i0 = (UINT)t0;
        *out_i1 = (UINT)t1;
        *out_frac = f;
        return TRUE;
    }
}

static BOOLEAN umd_needs_deriv(const G7_PIPELINE_STATE *st) {
    for (UINT i = 0; i < G7_TEXTURE_INPUTS; ++i)
        if (st->textures[i] && st->tss[i][D3DDDITSS_MINFILTER] != st->tss[i][D3DDDITSS_MAGFILTER])
            return TRUE;
    return FALSE;
}

static BOOLEAN umd_tex_use_linear(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                                   FLOAT du_dx, FLOAT dv_dx, FLOAT du_dy, FLOAT dv_dy,
                                   FLOAT extra_lod_bias) {
    UINT min_filter = st->tss[rc->stage][D3DDDITSS_MINFILTER];
    BOOLEAN min_lin = min_filter == D3DDDITEXF_LINEAR || min_filter == D3DDDITEXF_ANISOTROPIC;
    BOOLEAN mag_lin = (st->tss[rc->stage][D3DDDITSS_MAGFILTER] == D3DDDITEXF_LINEAR) ? TRUE : FALSE;
    if (min_lin == mag_lin)
        return mag_lin;

    double ux = umd_is_finite_f(du_dx) ? (double)du_dx * (double)rc->tex_width  : 0.0;
    double vx = umd_is_finite_f(dv_dx) ? (double)dv_dx * (double)rc->tex_height : 0.0;
    double uy = umd_is_finite_f(du_dy) ? (double)du_dy * (double)rc->tex_width  : 0.0;
    double vy = umd_is_finite_f(dv_dy) ? (double)dv_dy * (double)rc->tex_height : 0.0;

    double rx2 = ux * ux + vx * vx;
    double ry2 = uy * uy + vy * vy;
    double rho2 = (rx2 > ry2) ? rx2 : ry2;
    if (!umd_is_finite_d(rho2))
        return min_lin;

    FLOAT sampler_bias = umd_ps_u2f(st->tss[rc->stage][D3DDDITSS_MIPMAPLODBIAS]);
    double bias = 0.0;
    if (umd_is_finite_f(sampler_bias))
        bias += (double)sampler_bias;
    if (umd_is_finite_f(extra_lod_bias))
        bias += (double)extra_lod_bias;

    BOOLEAN is_min;
    if (bias == 0.0) {
        is_min = (rho2 > 1.0 + 1e-6) ? TRUE : FALSE;
    } else if (bias >= 64.0) {
        is_min = (rho2 > 0.0) ? TRUE : FALSE;
    } else if (bias <= -64.0) {
        is_min = FALSE;
    } else {
        double thresh = umd_ps_exp2_d(-2.0 * bias);
        is_min = (rho2 > thresh * (1.0 + 1e-6)) ? TRUE : FALSE;
    }
    return is_min ? min_lin : mag_lin;
}

static UINT32 umd_sample_tex_point_u32(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                                        FLOAT u, FLOAT v) {
    UINT addr_u = st->tss[rc->stage][D3DDDITSS_ADDRESSU];
    UINT addr_v = st->tss[rc->stage][D3DDDITSS_ADDRESSV];
    UINT32 border = st->tss[rc->stage][D3DDDITSS_BORDERCOLOR];
    UINT ix = 0u, iy = 0u;
    BOOLEAN bx = FALSE, by = FALSE;
    if (!umd_tex_axis_point(u, addr_u, rc->tex_width, &ix, &bx) ||
        !umd_tex_axis_point(v, addr_v, rc->tex_height, &iy, &by))
        return border;
    return umd_fetch_texel(rc, ix, iy, (bx || by) ? TRUE : FALSE, border);
}

static void umd_sample_tex_linear_rgba(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                                        FLOAT u, FLOAT v, FLOAT out_rgba[4]) {
    UINT addr_u = st->tss[rc->stage][D3DDDITSS_ADDRESSU];
    UINT addr_v = st->tss[rc->stage][D3DDDITSS_ADDRESSV];
    UINT32 border = st->tss[rc->stage][D3DDDITSS_BORDERCOLOR];

    UINT u0 = 0u, u1 = 0u, v0 = 0u, v1 = 0u;
    BOOLEAN ub0 = FALSE, ub1 = FALSE, vb0 = FALSE, vb1 = FALSE;
    FLOAT fx = 0.0f, fy = 0.0f;
    if (!umd_tex_axis_linear(u, addr_u, rc->tex_width, &u0, &u1, &ub0, &ub1, &fx) ||
        !umd_tex_axis_linear(v, addr_v, rc->tex_height, &v0, &v1, &vb0, &vb1, &fy)) {
        umd_unpack_argb(border, out_rgba);
        return;
    }

    UINT32 p00 = umd_fetch_texel(rc, u0, v0, (ub0 || vb0) ? TRUE : FALSE, border);
    UINT32 p10 = umd_fetch_texel(rc, u1, v0, (ub1 || vb0) ? TRUE : FALSE, border);
    UINT32 p01 = umd_fetch_texel(rc, u0, v1, (ub0 || vb1) ? TRUE : FALSE, border);
    UINT32 p11 = umd_fetch_texel(rc, u1, v1, (ub1 || vb1) ? TRUE : FALSE, border);

    FLOAT c00[4], c10[4], c01[4], c11[4];
    umd_unpack_argb(p00, c00);
    umd_unpack_argb(p10, c10);
    umd_unpack_argb(p01, c01);
    umd_unpack_argb(p11, c11);

    for (UINT ch = 0u; ch < 4u; ch++) {
        FLOAT top = c00[ch] + (c10[ch] - c00[ch]) * fx;
        FLOAT bot = c01[ch] + (c11[ch] - c01[ch]) * fx;
        out_rgba[ch] = top + (bot - top) * fy;
    }
}

/* Two bilinear taps along the principal axis of the pixel footprint.
 * Form J * transpose(J) in texel space, so rotated and non-square
 * footprints choose the right axis. A 1x sampler retains bilinear. */
static void umd_sample_minified(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                                FLOAT u, FLOAT v, FLOAT ux, FLOAT vx, FLOAT uy, FLOAT vy,
                                FLOAT out[4]) {
    const UINT *sampler = st->tss[rc->stage];
    if (sampler[D3DDDITSS_MINFILTER] == D3DDDITEXF_ANISOTROPIC &&
        sampler[D3DDDITSS_MAXANISOTROPY] >= 2) {
        ux *= rc->tex_width; uy *= rc->tex_width;
        vx *= rc->tex_height; vy *= rc->tex_height;
        FLOAT a = ux*ux + uy*uy, b = ux*vx + uy*vy, c = vx*vx + vy*vy;
        FLOAT disc = (a-c)*(a-c) + 4*b*b;
        if (disc > 0 && umd_is_finite_f(disc)) {
            FLOAT gap = disc * umd_ps_rsq(disc);
            FLOAT major = (a+c+gap) * 0.5f;
            FLOAT minor = (a+c-gap) * 0.5f;
            if (major > 1.0f && major > 2.25f * minor) {
                FLOAT dx = a >= c ? major-c : b;
                FLOAT dy = a >= c ? b : major-a;
                FLOAT norm = dx*dx + dy*dy;
                if (norm > 0 && umd_is_finite_f(norm)) {
                    FLOAT k = 0.25f * major * umd_ps_rsq(major) * umd_ps_rsq(norm);
                    FLOAT du = dx*k / rc->tex_width, dv = dy*k / rc->tex_height;
                    FLOAT second[4];
                    umd_sample_tex_linear_rgba(rc, st, u-du, v-dv, out);
                    umd_sample_tex_linear_rgba(rc, st, u+du, v+dv, second);
                    for (UINT i = 0; i < 4; ++i) out[i] = (out[i] + second[i]) * 0.5f;
                    return;
                }
            }
        }
    }
    umd_sample_tex_linear_rgba(rc, st, u, v, out);
}

static void umd_sample_tex_rgba(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                                 FLOAT u, FLOAT v,
                                 FLOAT du_dx, FLOAT dv_dx, FLOAT du_dy, FLOAT dv_dy,
                                 FLOAT lod_bias, FLOAT out_rgba[4]) {
    if (umd_tex_use_linear(rc, st, du_dx, dv_dx, du_dy, dv_dy, lod_bias)) {
        umd_sample_minified(rc, st, u, v, du_dx, dv_dx, du_dy, dv_dy, out_rgba);
    } else {
        UINT32 px = umd_sample_tex_point_u32(rc, st, u, v);
        umd_unpack_argb(px, out_rgba);
    }
}

static UINT32 umd_sample_tex_filtered(const G7_TEX_VIEW *rc, const G7_PIPELINE_STATE *st,
                                       FLOAT u, FLOAT v,
                                       FLOAT du_dx, FLOAT dv_dx, FLOAT du_dy, FLOAT dv_dy) {
    if (!rc->tex_ptr || rc->tex_width == 0u || rc->tex_height == 0u)
        return 0xFFFFFFFFu;
    if (!umd_tex_use_linear(rc, st, du_dx, dv_dx, du_dy, dv_dy, 0.0f))
        return umd_sample_tex_point_u32(rc, st, u, v);
    FLOAT rgba[4];
    umd_sample_minified(rc, st, u, v, du_dx, dv_dx, du_dy, dv_dy, rgba);
    return umd_pack_color(rgba[0], rgba[1], rgba[2], rgba[3]);
}
#endif

static void umd_tss_arg(UINT arg, UINT32 diffuse, UINT32 current, UINT32 texel, UINT32 tfactor, UINT32 constant,
                        UINT32 *r, UINT32 *g, UINT32 *b, UINT32 *a) {
    UINT32 src = diffuse;
    switch (arg & D3DTA_SELECTMASK) {
    case D3DTA_TEXTURE:  src = texel; break;
    case D3DTA_TFACTOR:  src = tfactor; break;
    case D3DTA_CONSTANT: src = constant; break;
    case D3DTA_CURRENT:  src = current; break;
    case D3DTA_DIFFUSE:
    default:             src = diffuse; break;
    }

    UINT32 cr = (src >> 16u) & 0xFFu;
    UINT32 cg = (src >> 8u) & 0xFFu;
    UINT32 cb = src & 0xFFu;
    UINT32 ca = (src >> 24u) & 0xFFu;

    if (arg & D3DTA_ALPHAREPLICATE) {
        cr = ca;
        cg = ca;
        cb = ca;
    }
    if (arg & D3DTA_COMPLEMENT) {
        cr = 255u - cr;
        cg = 255u - cg;
        cb = 255u - cb;
        ca = 255u - ca;
    }
    *r = cr;
    *g = cg;
    *b = cb;
    *a = ca;
}

static UINT32 umd_tss_combine_ch(UINT op, UINT32 c1, UINT32 c2) {
    INT v;
    switch (op) {
    case D3DTOP_SELECTARG1: return c1;
    case D3DTOP_SELECTARG2: return c2;
    case D3DTOP_MODULATE:   return (c1 * c2 + 127u) / 255u;
    case D3DTOP_MODULATE2X: v = (INT)((c1 * c2 * 2u + 127u) / 255u); return v > 255 ? 255u : (UINT32)v;
    case D3DTOP_MODULATE4X: v = (INT)((c1 * c2 * 4u + 127u) / 255u); return v > 255 ? 255u : (UINT32)v;
    case D3DTOP_ADD:        v = (INT)c1 + (INT)c2; return v > 255 ? 255u : (UINT32)v;
    case D3DTOP_ADDSIGNED:  v = (INT)c1 + (INT)c2 - 128; return v < 0 ? 0u : (v > 255 ? 255u : (UINT32)v);
    case D3DTOP_SUBTRACT:   v = (INT)c1 - (INT)c2; return v < 0 ? 0u : (UINT32)v;
    default:                return c1;
    }
}

static BOOLEAN umd_alpha_test(UINT func, UINT32 alpha, UINT32 ref) {
    switch (func) {
    case D3DCMP_NEVER:        return FALSE;
    case D3DCMP_LESS:         return alpha < ref;
    case D3DCMP_EQUAL:        return alpha == ref;
    case D3DCMP_LESSEQUAL:    return alpha <= ref;
    case D3DCMP_GREATER:      return alpha > ref;
    case D3DCMP_NOTEQUAL:     return alpha != ref;
    case D3DCMP_GREATEREQUAL: return alpha >= ref;
    case D3DCMP_ALWAYS:
    default:                  return TRUE;
    }
}

static void umd_blend_factor(UINT factor,
                             UINT32 sr, UINT32 sg, UINT32 sb, UINT32 sa,
                             UINT32 dr, UINT32 dg, UINT32 db, UINT32 da,
#ifdef G7_LAB_PS20
                             UINT32 bfac,
#endif
                             UINT32 *fr, UINT32 *fg, UINT32 *fb, UINT32 *fa) {
    switch (factor) {
    case D3DBLEND_ZERO:         *fr = 0u;        *fg = 0u;        *fb = 0u;        *fa = 0u;        break;
    case D3DBLEND_ONE:          *fr = 255u;      *fg = 255u;      *fb = 255u;      *fa = 255u;      break;
    case D3DBLEND_SRCCOLOR:     *fr = sr;        *fg = sg;        *fb = sb;        *fa = sa;        break;
    case D3DBLEND_INVSRCCOLOR:  *fr = 255u - sr; *fg = 255u - sg; *fb = 255u - sb; *fa = 255u - sa; break;
    case D3DBLEND_SRCALPHA:     *fr = sa;        *fg = sa;        *fb = sa;        *fa = sa;        break;
    case D3DBLEND_INVSRCALPHA:  *fr = 255u - sa; *fg = 255u - sa; *fb = 255u - sa; *fa = 255u - sa; break;
    case D3DBLEND_DESTALPHA:    *fr = da;        *fg = da;        *fb = da;        *fa = da;        break;
    case D3DBLEND_INVDESTALPHA: *fr = 255u - da; *fg = 255u - da; *fb = 255u - da; *fa = 255u - da; break;
    case D3DBLEND_DESTCOLOR:    *fr = dr;        *fg = dg;        *fb = db;        *fa = da;        break;
    case D3DBLEND_INVDESTCOLOR: *fr = 255u - dr; *fg = 255u - dg; *fb = 255u - db; *fa = 255u - da; break;
#ifdef G7_LAB_PS20
    case D3DBLEND_SRCALPHASAT: {
        UINT32 inv_da = 255u - da;
        UINT32 f = (sa < inv_da) ? sa : inv_da;
        *fr = f; *fg = f; *fb = f; *fa = 255u;
        break;
    }
    case D3DBLEND_BLENDFACTOR:
        *fr = (bfac >> 16u) & 0xFFu;
        *fg = (bfac >> 8u) & 0xFFu;
        *fb = bfac & 0xFFu;
        *fa = (bfac >> 24u) & 0xFFu;
        break;
    case D3DBLEND_INVBLENDFACTOR:
        *fr = 255u - ((bfac >> 16u) & 0xFFu);
        *fg = 255u - ((bfac >> 8u) & 0xFFu);
        *fb = 255u - (bfac & 0xFFu);
        *fa = 255u - ((bfac >> 24u) & 0xFFu);
        break;
#endif
    default:                    *fr = 255u;      *fg = 255u;      *fb = 255u;      *fa = 255u;      break;
    }
}

static UINT32 umd_blend_op(UINT op, UINT32 s, UINT32 sf, UINT32 d, UINT32 df) {
    UINT32 a = (s * sf + 127u) / 255u;
    UINT32 b = (d * df + 127u) / 255u;
    INT v;
    switch (op) {
    case D3DBLENDOP_SUBTRACT:    v = (INT)a - (INT)b; return v < 0 ? 0u : (UINT32)v;
    case D3DBLENDOP_REVSUBTRACT: v = (INT)b - (INT)a; return v < 0 ? 0u : (UINT32)v;
    case D3DBLENDOP_MIN:         return s < d ? s : d;
    case D3DBLENDOP_MAX:         return s > d ? s : d;
    case D3DBLENDOP_ADD:
    default:                     v = (INT)a + (INT)b; return v > 255 ? 255u : (UINT32)v;
    }
}

#ifdef G7_LAB_PS20
typedef struct {
    const G7_RASTER_CTX *rc;
    const G7_PIPELINE_STATE *state;
} G7_SAMPLER;

static void umd_ps_sample(void *ctx, UINT index, FLOAT u, FLOAT v,
                          FLOAT du_dx, FLOAT dv_dx, FLOAT du_dy, FLOAT dv_dy,
                          FLOAT lod_bias, FLOAT out_rgba[4]) {
    const G7_SAMPLER *sampler = (const G7_SAMPLER *)ctx;
    if (index >= G7_TEXTURE_INPUTS || !sampler->rc->tex[index].tex_ptr) {
        /* D3D9 pixel shader unbound sampler returns opaque black (0, 0, 0, 1). */
        out_rgba[0] = 0.0f;
        out_rgba[1] = 0.0f;
        out_rgba[2] = 0.0f;
        out_rgba[3] = 1.0f;
        return;
    }
    umd_sample_tex_rgba(&sampler->rc->tex[index], sampler->state, u, v,
                         du_dx, dv_dx, du_dy, dv_dy, lod_bias, out_rgba);
}

static void umd_write_pixel_ex(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                               LONG x, LONG y, UINT32 diffuse, FLOAT u, FLOAT v, FLOAT fog,
                               FLOAT z, BOOLEAN is_ccw, const G7_TEX_DERIV *td) {
#else
static void umd_write_pixel(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                            LONG x, LONG y, UINT32 diffuse, FLOAT u, FLOAT v, FLOAT fog) {
#endif
    if (x < rc->clip.left || x >= rc->clip.right || y < rc->clip.top || y >= rc->clip.bottom)
        return;

    UINT32 sr, sg, sb, sa;

#ifdef G7_LAB_PS20
    if (st->ps) {
        FLOAT color[4] = { ((diffuse >> 16) & 255u) / 255.0f, ((diffuse >> 8) & 255u) / 255.0f,
                           (diffuse & 255u) / 255.0f, (diffuse >> 24) / 255.0f };
        FLOAT tc[8] = { u, v, 0, 1, td ? td->u1 : 0, td ? td->v1 : 0, 0, 1 }, out[4];
        FLOAT tc_dx[8] = {0}, tc_dy[8] = {0};
        const FLOAT *p_dx = NULL, *p_dy = NULL;
        if (td && td->valid && rc->textured && umd_needs_deriv(st)) {
            tc_dx[0] = td->du_dx; tc_dx[1] = td->dv_dx; tc_dx[2] = 0.0f; tc_dx[3] = 0.0f;
            tc_dy[0] = td->du_dy; tc_dy[1] = td->dv_dy; tc_dy[2] = 0.0f; tc_dy[3] = 0.0f;
            tc_dx[4] = td->du1_dx; tc_dx[5] = td->dv1_dx;
            tc_dy[4] = td->du1_dy; tc_dy[5] = td->dv1_dy;
            p_dx = tc_dx;
            p_dy = tc_dy;
        }
        FLOAT ps_depth = 0.0f;
        BOOLEAN ps_depth_written = FALSE;
        BOOLEAN discard = FALSE;
        G7_SAMPLER sampler = { rc, st };
        if (!umd_ps_execute(st->ps->code, st->ps->words, st->ps_constants,
                            color, tc, p_dx, p_dy, &sampler, umd_ps_sample, out,
                            &ps_depth, &ps_depth_written, &discard) || discard)
            return;
        if (ps_depth_written)
            z = ps_depth;
        sr = umd_f_to_u8(out[0]);
        sg = umd_f_to_u8(out[1]);
        sb = umd_f_to_u8(out[2]);
        sa = umd_f_to_u8(out[3]);
    } else
#endif
    {
        UINT32 current = diffuse;
        sr = (diffuse >> 16u) & 255u;
        sg = (diffuse >> 8u) & 255u;
        sb = diffuse & 255u;
        sa = diffuse >> 24u;
        for (UINT i = 0; i < G7_TEXTURE_INPUTS; ++i) {
            const UINT *stage = st->tss[i];
            UINT color_op = stage[D3DDDITSS_COLOROP], alpha_op = stage[D3DDDITSS_ALPHAOP];
            if (color_op == D3DTOP_DISABLE) break;
            const G7_TEX_VIEW *view = &rc->tex[i];
#ifdef G7_LAB_PS20
            BOOLEAN second = stage[D3DDDITSS_TEXCOORDINDEX] == 1u && td;
            UINT32 texel = umd_sample_tex_filtered(view, st, second ? td->u1 : u, second ? td->v1 : v,
                    second ? td->du1_dx : td ? td->du_dx : 0,
                    second ? td->dv1_dx : td ? td->dv_dx : 0,
                    second ? td->du1_dy : td ? td->du_dy : 0,
                    second ? td->dv1_dy : td ? td->dv_dy : 0);
#else
            UINT32 texel = umd_sample_tex(view, st, u, v);
#endif
            UINT32 tfactor = st->rs[D3DDDIRS_TEXTUREFACTOR];
            UINT32 tconst = stage[D3DDDITSS_CONSTANT];
            UINT32 c1r, c1g, c1b, c1a, c2r, c2g, c2b, c2a;
            umd_tss_arg(stage[D3DDDITSS_COLORARG1], diffuse, current, texel, tfactor, tconst,
                        &c1r, &c1g, &c1b, &c1a);
            umd_tss_arg(stage[D3DDDITSS_COLORARG2], diffuse, current, texel, tfactor, tconst,
                        &c2r, &c2g, &c2b, &c2a);
            sr = umd_tss_combine_ch(color_op, c1r, c2r);
            sg = umd_tss_combine_ch(color_op, c1g, c2g);
            sb = umd_tss_combine_ch(color_op, c1b, c2b);

            if (alpha_op == D3DTOP_DISABLE) {
                sa = (current >> 24u) & 0xFFu;
            } else {
                UINT32 a1r, a1g, a1b, a1a, a2r, a2g, a2b, a2a;
                umd_tss_arg(stage[D3DDDITSS_ALPHAARG1], diffuse, current, texel, tfactor, tconst,
                            &a1r, &a1g, &a1b, &a1a);
                umd_tss_arg(stage[D3DDDITSS_ALPHAARG2], diffuse, current, texel, tfactor, tconst,
                            &a2r, &a2g, &a2b, &a2a);
                sa = umd_tss_combine_ch(alpha_op, a1a, a2a);
            }
            current = (sa << 24) | (sr << 16) | (sg << 8) | sb;
        }
    }

    if (st->rs[D3DDDIRS_ALPHATESTENABLE]) {
        if (!umd_alpha_test(st->rs[D3DDDIRS_ALPHAFUNC], sa, st->rs[D3DDDIRS_ALPHAREF] & 0xFFu))
            return;
    }

#ifdef G7_LAB_PS20
    if (rc->use_z || rc->use_stencil) {
        if (!umd_depth_stencil_test_and_write(rc->ds_ptr, rc->ds_pitch,
                                              rc->ds_width, rc->ds_height,
                                              rc->ds_format,
                                              rc->use_z, rc->use_stencil,
                                              st, x, y, z, is_ccw))
            return;
    }
#endif

    UINT32 mask = st->rs[D3DDDIRS_COLORWRITEENABLE] & 0x0Fu;
    if (mask == 0u)
        return;

    if (st->rs[D3DDDIRS_FOGENABLE]) {
        /* Separate interpolated vertex fog affects RGB, never source alpha. */
        UINT32 fc = st->rs[D3DDDIRS_FOGCOLOR];
        UINT f = umd_f_to_u8(fog);
        sr = (f * sr + (255u - f) * ((fc >> 16) & 255u) + 127u) / 255u;
        sg = (f * sg + (255u - f) * ((fc >> 8) & 255u) + 127u) / 255u;
        sb = (f * sb + (255u - f) * (fc & 255u) + 127u) / 255u;
    }

    UINT32 *dst_px = (UINT32 *)(rc->rt_ptr + (SIZE_T)y * (SIZE_T)rc->rt_pitch) + x;
    UINT32 dst = *dst_px;

    UINT32 out_r = sr, out_g = sg, out_b = sb, out_a = sa;
    if (st->rs[D3DDDIRS_ALPHABLENDENABLE]) {
        UINT32 dr = (dst >> 16u) & 0xFFu;
        UINT32 dg = (dst >> 8u) & 0xFFu;
        UINT32 db = dst & 0xFFu;
        UINT32 da = rc->rt_is_xrgb ? 255u : ((dst >> 24u) & 0xFFu);
        UINT32 sfr, sfg, sfb, sfa, dfr, dfg, dfb, dfa;
#ifdef G7_LAB_PS20
        UINT32 bfac = st->rs[D3DDDIRS_BLENDFACTOR];
        umd_blend_factor(st->rs[D3DDDIRS_SRCBLEND], sr, sg, sb, sa, dr, dg, db, da, bfac,
                         &sfr, &sfg, &sfb, &sfa);
        umd_blend_factor(st->rs[D3DDDIRS_DESTBLEND], sr, sg, sb, sa, dr, dg, db, da, bfac,
                         &dfr, &dfg, &dfb, &dfa);
#else
        umd_blend_factor(st->rs[D3DDDIRS_SRCBLEND], sr, sg, sb, sa, dr, dg, db, da,
                         &sfr, &sfg, &sfb, &sfa);
        umd_blend_factor(st->rs[D3DDDIRS_DESTBLEND], sr, sg, sb, sa, dr, dg, db, da,
                         &dfr, &dfg, &dfb, &dfa);
#endif
        UINT op = st->rs[D3DDDIRS_BLENDOP];
        out_r = umd_blend_op(op, sr, sfr, dr, dfr);
        out_g = umd_blend_op(op, sg, sfg, dg, dfg);
        out_b = umd_blend_op(op, sb, sfb, db, dfb);
#ifdef G7_LAB_PS20
        if (st->rs[D3DDDIRS_SEPARATEALPHABLENDENABLE]) {
            UINT32 asfr, asfg, asfb, asfa, adfr, adfg, adfb, adfa;
            umd_blend_factor(st->rs[D3DDDIRS_SRCBLENDALPHA], sr, sg, sb, sa, dr, dg, db, da, bfac,
                             &asfr, &asfg, &asfb, &asfa);
            umd_blend_factor(st->rs[D3DDDIRS_DESTBLENDALPHA], sr, sg, sb, sa, dr, dg, db, da, bfac,
                             &adfr, &adfg, &adfb, &adfa);
            out_a = umd_blend_op(st->rs[D3DDDIRS_BLENDOPALPHA], sa, asfa, da, adfa);
        } else {
            out_a = umd_blend_op(op, sa, sfa, da, dfa);
        }
#else
        out_a = umd_blend_op(op, sa, sfa, da, dfa);
#endif
    }

    UINT32 px = (out_a << 24u) | (out_r << 16u) | (out_g << 8u) | out_b;
    if (mask != 0x0Fu) {
        UINT32 bitmask = 0u;
        if (mask & 1u) bitmask |= 0x00FF0000u; /* R */
        if (mask & 2u) bitmask |= 0x0000FF00u; /* G */
        if (mask & 4u) bitmask |= 0x000000FFu; /* B */
        if (mask & 8u) bitmask |= 0xFF000000u; /* A */
        px = (dst & ~bitmask) | (px & bitmask);
    }
    if (rc->rt_is_xrgb)
        px |= 0xFF000000u;
    *dst_px = px;
}

static void umd_raster_point(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                             const G7_SW_VERT *v) {
    LONG x = (LONG)umd_floor_to_int(v->x + 0.5f);
    LONG y = (LONG)umd_floor_to_int(v->y + 0.5f);
#ifdef G7_LAB_PS20
    G7_TEX_DERIV td = { .valid = TRUE, .u1 = v->u1, .v1 = v->v1 };
    umd_write_pixel_ex(rc, st, x, y, umd_pack_color(v->r, v->g, v->b, v->a),
                       v->u, v->v, v->fog, v->z, FALSE, &td);
#else
    umd_write_pixel(rc, st, x, y, umd_pack_color(v->r, v->g, v->b, v->a), v->u, v->v, v->fog);
#endif
}

static void umd_raster_line(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                            const G7_SW_VERT *a, const G7_SW_VERT *b) {
    FLOAT dx = b->x - a->x;
    FLOAT dy = b->y - a->y;
    FLOAT adx = dx < 0.0f ? -dx : dx;
    FLOAT ady = dy < 0.0f ? -dy : dy;
    FLOAT steps_f = adx > ady ? adx : ady;
    INT steps = (INT)umd_floor_to_int(steps_f + 0.5f);
    if (steps <= 0) {
        umd_raster_point(rc, st, a);
        return;
    }
    if (steps > 16384)
        steps = 16384;
    INT end = st->rs[D3DDDIRS_LASTPIXEL] ? steps : (steps - 1);
    BOOLEAN flat = (st->rs[D3DDDIRS_SHADEMODE] == D3DSHADE_FLAT) ? TRUE : FALSE;
    UINT32 flat_col = umd_pack_color(a->r, a->g, a->b, a->a);
    FLOAT inv = 1.0f / (FLOAT)steps;
#ifdef G7_LAB_PS20
    G7_TEX_DERIV td = { .du_dx = (b->u - a->u) * inv, .dv_dx = (b->v - a->v) * inv,
                        .du1_dx = (b->u1 - a->u1) * inv, .dv1_dx = (b->v1 - a->v1) * inv,
                        .valid = TRUE };
#endif

    for (INT i = 0; i <= end; i++) {
        FLOAT t = (FLOAT)i * inv;
        LONG x = (LONG)umd_floor_to_int(a->x + dx * t + 0.5f);
        LONG y = (LONG)umd_floor_to_int(a->y + dy * t + 0.5f);
        UINT32 col = flat ? flat_col : umd_pack_color(a->r + (b->r - a->r) * t,
                                                      a->g + (b->g - a->g) * t,
                                                      a->b + (b->b - a->b) * t,
                                                      a->a + (b->a - a->a) * t);
        FLOAT u = a->u + (b->u - a->u) * t;
        FLOAT v = a->v + (b->v - a->v) * t;
#ifdef G7_LAB_PS20
        td.u1 = a->u1 + (b->u1 - a->u1) * t;
        td.v1 = a->v1 + (b->v1 - a->v1) * t;
        FLOAT z = a->z + (b->z - a->z) * t;
        umd_write_pixel_ex(rc, st, x, y, col, u, v, a->fog + (b->fog - a->fog) * t, z, FALSE, &td);
#else
        umd_write_pixel(rc, st, x, y, col, u, v, a->fog + (b->fog - a->fog) * t);
#endif
    }
}

static BOOLEAN umd_edge_is_top_left(double ax, double ay, double bx, double by) {
    return (by < ay) || (by == ay && bx > ax);
}

static void umd_raster_triangle(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                G7_SW_VERT v0, G7_SW_VERT v1, G7_SW_VERT v2) {
    double area2 = ((double)v1.x - (double)v0.x) * ((double)v2.y - (double)v0.y) -
                   ((double)v1.y - (double)v0.y) * ((double)v2.x - (double)v0.x);
    if (area2 == 0.0)
        return;

    UINT cull = st->rs[D3DDDIRS_CULLMODE];
    if (cull == D3DCULL_CW && area2 > 0.0)
        return;
    if (cull == D3DCULL_CCW && area2 < 0.0)
        return;

    /* Preserve provoking vertex v0 color and original facing before any winding swap. */
    UINT32 flat_col = umd_pack_color(v0.r, v0.g, v0.b, v0.a);
    BOOLEAN flat = (st->rs[D3DDDIRS_SHADEMODE] == D3DSHADE_FLAT) ? TRUE : FALSE;
#ifdef G7_LAB_PS20
    BOOLEAN is_ccw = (area2 < 0.0) ? TRUE : FALSE;
#endif

    if (area2 < 0.0) {
        G7_SW_VERT tmp = v1;
        v1 = v2;
        v2 = tmp;
        area2 = -area2;
    }

    UINT fill = st->rs[D3DDDIRS_FILLMODE];
    if (fill == D3DFILL_POINT) {
        umd_raster_point(rc, st, &v0);
        umd_raster_point(rc, st, &v1);
        umd_raster_point(rc, st, &v2);
        return;
    }
    if (fill == D3DFILL_WIREFRAME) {
        umd_raster_line(rc, st, &v0, &v1);
        umd_raster_line(rc, st, &v1, &v2);
        umd_raster_line(rc, st, &v2, &v0);
        return;
    }

    FLOAT min_xf = v0.x < v1.x ? v0.x : v1.x;
    if (v2.x < min_xf) min_xf = v2.x;
    FLOAT max_xf = v0.x > v1.x ? v0.x : v1.x;
    if (v2.x > max_xf) max_xf = v2.x;
    FLOAT min_yf = v0.y < v1.y ? v0.y : v1.y;
    if (v2.y < min_yf) min_yf = v2.y;
    FLOAT max_yf = v0.y > v1.y ? v0.y : v1.y;
    if (v2.y > max_yf) max_yf = v2.y;

    FLOAT cl = (FLOAT)rc->clip.left;
    FLOAT ct = (FLOAT)rc->clip.top;
    FLOAT cr = (FLOAT)rc->clip.right;
    FLOAT cb = (FLOAT)rc->clip.bottom;
    if (!(min_xf < cr) || !(max_xf >= cl - 1.0f) ||
        !(min_yf < cb) || !(max_yf >= ct - 1.0f))
        return;
    if (min_xf < cl) min_xf = cl;
    if (max_xf > cr) max_xf = cr;
    if (min_yf < ct) min_yf = ct;
    if (max_yf > cb) max_yf = cb;

    LONG min_x = (LONG)umd_floor_to_int(min_xf);
    LONG max_x = (LONG)umd_floor_to_int(max_xf) + 1;
    LONG min_y = (LONG)umd_floor_to_int(min_yf);
    LONG max_y = (LONG)umd_floor_to_int(max_yf) + 1;

    if (min_x < rc->clip.left) min_x = rc->clip.left;
    if (min_y < rc->clip.top) min_y = rc->clip.top;
    if (max_x > rc->clip.right) max_x = rc->clip.right;
    if (max_y > rc->clip.bottom) max_y = rc->clip.bottom;
    if (min_x >= max_x || min_y >= max_y)
        return;

    BOOLEAN tl0 = umd_edge_is_top_left((double)v1.x, (double)v1.y, (double)v2.x, (double)v2.y);
    BOOLEAN tl1 = umd_edge_is_top_left((double)v2.x, (double)v2.y, (double)v0.x, (double)v0.y);
    BOOLEAN tl2 = umd_edge_is_top_left((double)v0.x, (double)v0.y, (double)v1.x, (double)v1.y);
    double inv_area = 1.0 / area2;
#ifdef G7_LAB_PS20
    BOOLEAN interp_tc = (rc->textured || st->ps != NULL) ? TRUE : FALSE;
    BOOLEAN persp = (v0.rhw > 0.0f && v1.rhw > 0.0f && v2.rhw > 0.0f) ? TRUE : FALSE;
    BOOLEAN need_deriv = (rc->textured && umd_needs_deriv(st)) ? TRUE : FALSE;
    double dw0_x = 0.0, dw0_y = 0.0, dw1_x = 0.0, dw1_y = 0.0, dw2_x = 0.0, dw2_y = 0.0;
    double dq_x = 0.0, dq_y = 0.0, du_num_x = 0.0, du_num_y = 0.0, dv_num_x = 0.0, dv_num_y = 0.0;
    double du1_num_x = 0, du1_num_y = 0, dv1_num_x = 0, dv1_num_y = 0;
    G7_TEX_DERIV tri_td = { 0 };
    double z_bias = 0.0;
    FLOAT slope_scale = rc->use_z ? umd_ps_u2f(st->rs[D3DDDIRS_SLOPESCALEDEPTHBIAS]) : 0.0f;
    BOOLEAN need_slope = (rc->use_z && umd_is_finite_f(slope_scale) && slope_scale != 0.0f)
                             ? TRUE : FALSE;
    if (need_deriv || need_slope) {
        dw0_x = ((double)v1.y - (double)v2.y) * inv_area;
        dw0_y = ((double)v2.x - (double)v1.x) * inv_area;
        dw1_x = ((double)v2.y - (double)v0.y) * inv_area;
        dw1_y = ((double)v0.x - (double)v2.x) * inv_area;
        dw2_x = ((double)v0.y - (double)v1.y) * inv_area;
        dw2_y = ((double)v1.x - (double)v0.x) * inv_area;
    }
    if (rc->use_z) {
        if (need_slope) {
            double dz_dx = dw0_x * (double)v0.z + dw1_x * (double)v1.z + dw2_x * (double)v2.z;
            double dz_dy = dw0_y * (double)v0.z + dw1_y * (double)v1.z + dw2_y * (double)v2.z;
            if (dz_dx < 0.0) dz_dx = -dz_dx;
            if (dz_dy < 0.0) dz_dy = -dz_dy;
            double max_slope = (dz_dx > dz_dy) ? dz_dx : dz_dy;
            z_bias += max_slope * (double)slope_scale;
        }
        FLOAT const_bias = umd_ps_u2f(st->rs[D3DDDIRS_DEPTHBIAS]);
        if (umd_is_finite_f(const_bias))
            z_bias += (double)const_bias;
    }
    if (need_deriv) {
        if (persp) {
            double r0 = (double)v0.rhw, r1 = (double)v1.rhw, r2 = (double)v2.rhw;
            dq_x = dw0_x * r0 + dw1_x * r1 + dw2_x * r2;
            dq_y = dw0_y * r0 + dw1_y * r1 + dw2_y * r2;
            du_num_x = dw0_x * r0 * (double)v0.u + dw1_x * r1 * (double)v1.u + dw2_x * r2 * (double)v2.u;
            du_num_y = dw0_y * r0 * (double)v0.u + dw1_y * r1 * (double)v1.u + dw2_y * r2 * (double)v2.u;
            dv_num_x = dw0_x * r0 * (double)v0.v + dw1_x * r1 * (double)v1.v + dw2_x * r2 * (double)v2.v;
            dv_num_y = dw0_y * r0 * (double)v0.v + dw1_y * r1 * (double)v1.v + dw2_y * r2 * (double)v2.v;
            du1_num_x = dw0_x * r0 * (double)v0.u1 + dw1_x * r1 * (double)v1.u1 + dw2_x * r2 * (double)v2.u1;
            du1_num_y = dw0_y * r0 * (double)v0.u1 + dw1_y * r1 * (double)v1.u1 + dw2_y * r2 * (double)v2.u1;
            dv1_num_x = dw0_x * r0 * (double)v0.v1 + dw1_x * r1 * (double)v1.v1 + dw2_x * r2 * (double)v2.v1;
            dv1_num_y = dw0_y * r0 * (double)v0.v1 + dw1_y * r1 * (double)v1.v1 + dw2_y * r2 * (double)v2.v1;
        } else {
            tri_td.du_dx = (FLOAT)(dw0_x * (double)v0.u + dw1_x * (double)v1.u + dw2_x * (double)v2.u);
            tri_td.du_dy = (FLOAT)(dw0_y * (double)v0.u + dw1_y * (double)v1.u + dw2_y * (double)v2.u);
            tri_td.dv_dx = (FLOAT)(dw0_x * (double)v0.v + dw1_x * (double)v1.v + dw2_x * (double)v2.v);
            tri_td.dv_dy = (FLOAT)(dw0_y * (double)v0.v + dw1_y * (double)v1.v + dw2_y * (double)v2.v);
            tri_td.du1_dx = (FLOAT)(dw0_x * (double)v0.u1 + dw1_x * (double)v1.u1 + dw2_x * (double)v2.u1);
            tri_td.du1_dy = (FLOAT)(dw0_y * (double)v0.u1 + dw1_y * (double)v1.u1 + dw2_y * (double)v2.u1);
            tri_td.dv1_dx = (FLOAT)(dw0_x * (double)v0.v1 + dw1_x * (double)v1.v1 + dw2_x * (double)v2.v1);
            tri_td.dv1_dy = (FLOAT)(dw0_y * (double)v0.v1 + dw1_y * (double)v1.v1 + dw2_y * (double)v2.v1);
        }
        tri_td.valid = TRUE;
    }
#else
    BOOLEAN persp = (rc->textured && v0.rhw > 0.0f && v1.rhw > 0.0f && v2.rhw > 0.0f)
                        ? TRUE : FALSE;
#endif

    for (LONG py = min_y; py < max_y; py++) {
        double y = (double)py;
        for (LONG px = min_x; px < max_x; px++) {
            double x = (double)px;
            /* D3D9 pixel centers are at integer screen coordinates (px, py). */
            double e0 = ((double)v2.x - (double)v1.x) * (y - (double)v1.y) -
                        ((double)v2.y - (double)v1.y) * (x - (double)v1.x);
            double e1 = ((double)v0.x - (double)v2.x) * (y - (double)v2.y) -
                        ((double)v0.y - (double)v2.y) * (x - (double)v2.x);
            double e2 = ((double)v1.x - (double)v0.x) * (y - (double)v0.y) -
                        ((double)v1.y - (double)v0.y) * (x - (double)v0.x);

            if ((e0 < 0.0 || (e0 == 0.0 && !tl0)) ||
                (e1 < 0.0 || (e1 == 0.0 && !tl1)) ||
                (e2 < 0.0 || (e2 == 0.0 && !tl2)))
                continue;

            double w0d = e0 * inv_area;
            double w1d = e1 * inv_area;
            double w2d = e2 * inv_area;
            FLOAT w0 = (FLOAT)w0d;
            FLOAT w1 = (FLOAT)w1d;
            FLOAT w2 = (FLOAT)w2d;

            FLOAT u = 0.0f, v = 0.0f;
#ifdef G7_LAB_PS20
            double q0 = 0.0, q1 = 0.0, q2 = 0.0, inv_q = 0.0;
            BOOLEAN has_q = FALSE;
            if (persp) {
                q0 = w0d * (double)v0.rhw;
                q1 = w1d * (double)v1.rhw;
                q2 = w2d * (double)v2.rhw;
                double q_sum = q0 + q1 + q2;
                if (q_sum > 0.0) {
                    inv_q = 1.0 / q_sum;
                    has_q = TRUE;
                }
            }
            UINT32 col;
            if (flat) {
                col = flat_col;
            } else if (has_q) {
                col = umd_pack_color((FLOAT)((q0 * (double)v0.r + q1 * (double)v1.r + q2 * (double)v2.r) * inv_q),
                                     (FLOAT)((q0 * (double)v0.g + q1 * (double)v1.g + q2 * (double)v2.g) * inv_q),
                                     (FLOAT)((q0 * (double)v0.b + q1 * (double)v1.b + q2 * (double)v2.b) * inv_q),
                                     (FLOAT)((q0 * (double)v0.a + q1 * (double)v1.a + q2 * (double)v2.a) * inv_q));
            } else {
                col = umd_pack_color(w0 * v0.r + w1 * v1.r + w2 * v2.r,
                                     w0 * v0.g + w1 * v1.g + w2 * v2.g,
                                     w0 * v0.b + w1 * v1.b + w2 * v2.b,
                                     w0 * v0.a + w1 * v1.a + w2 * v2.a);
            }
            G7_TEX_DERIV px_td = tri_td;
            if (interp_tc) {
                if (has_q) {
                    double ud = (q0 * (double)v0.u + q1 * (double)v1.u + q2 * (double)v2.u) * inv_q;
                    double vd = (q0 * (double)v0.v + q1 * (double)v1.v + q2 * (double)v2.v) * inv_q;
                    double ud1 = (q0 * v0.u1 + q1 * v1.u1 + q2 * v2.u1) * inv_q;
                    double vd1 = (q0 * v0.v1 + q1 * v1.v1 + q2 * v2.v1) * inv_q;
                    px_td.u1 = (FLOAT)ud1;
                    px_td.v1 = (FLOAT)vd1;
                    u = (FLOAT)ud;
                    v = (FLOAT)vd;
                    if (need_deriv) {
                        px_td.du_dx = (FLOAT)((du_num_x - ud * dq_x) * inv_q);
                        px_td.du_dy = (FLOAT)((du_num_y - ud * dq_y) * inv_q);
                        px_td.dv_dx = (FLOAT)((dv_num_x - vd * dq_x) * inv_q);
                        px_td.dv_dy = (FLOAT)((dv_num_y - vd * dq_y) * inv_q);
                        px_td.du1_dx = (FLOAT)((du1_num_x - ud1 * dq_x) * inv_q);
                        px_td.du1_dy = (FLOAT)((du1_num_y - ud1 * dq_y) * inv_q);
                        px_td.dv1_dx = (FLOAT)((dv1_num_x - vd1 * dq_x) * inv_q);
                        px_td.dv1_dy = (FLOAT)((dv1_num_y - vd1 * dq_y) * inv_q);
                    }
                } else {
                    u = w0 * v0.u + w1 * v1.u + w2 * v2.u;
                    v = w0 * v0.v + w1 * v1.v + w2 * v2.v;
                    px_td.u1 = w0 * v0.u1 + w1 * v1.u1 + w2 * v2.u1;
                    px_td.v1 = w0 * v0.v1 + w1 * v1.v1 + w2 * v2.v1;
                }
            }
            FLOAT z = (FLOAT)(w0d * (double)v0.z + w1d * (double)v1.z + w2d * (double)v2.z + z_bias);
            umd_write_pixel_ex(rc, st, px, py, col, u, v,
                               w0 * v0.fog + w1 * v1.fog + w2 * v2.fog,
                               z, is_ccw, interp_tc ? &px_td : NULL);
#else
            UINT32 col = flat ? flat_col
                              : umd_pack_color(w0 * v0.r + w1 * v1.r + w2 * v2.r,
                                               w0 * v0.g + w1 * v1.g + w2 * v2.g,
                                               w0 * v0.b + w1 * v1.b + w2 * v2.b,
                                               w0 * v0.a + w1 * v1.a + w2 * v2.a);
            if (rc->textured) {
                if (persp) {
                    FLOAT q0 = w0 * v0.rhw;
                    FLOAT q1 = w1 * v1.rhw;
                    FLOAT q2 = w2 * v2.rhw;
                    FLOAT inv_q = 1.0f / (q0 + q1 + q2);
                    u = (q0 * v0.u + q1 * v1.u + q2 * v2.u) * inv_q;
                    v = (q0 * v0.v + q1 * v1.v + q2 * v2.v) * inv_q;
                } else {
                    u = w0 * v0.u + w1 * v1.u + w2 * v2.u;
                    v = w0 * v0.v + w1 * v1.v + w2 * v2.v;
                }
            }
            umd_write_pixel(rc, st, px, py, col, u, v,
                            w0 * v0.fog + w1 * v1.fog + w2 * v2.fog);
#endif
        }
    }
}

#ifdef G7_LAB_PS20
#include "umd_triangle.inc"

typedef struct {
    FLOAT x, y, w, h, min_z, max_z;
} G7_VIEWPORT;

typedef struct {
    FLOAT clip_x, clip_y, clip_z, clip_w;
    FLOAT r, g, b, a;
    FLOAT u, v, fog, u1, v1;
} G7_CLIP_VERT;

static UINT umd_clip_outcode(FLOAT cx, FLOAT cy, FLOAT cz, FLOAT cw) {
    if (!umd_is_finite_f(cx) || !umd_is_finite_f(cy) ||
        !umd_is_finite_f(cz) || !umd_is_finite_f(cw))
        return 0x80u;
    UINT oc = 0u;
    if (cz < 0.0f)  oc |= 0x01u;
    if (cz > cw)    oc |= 0x02u;
    if (cx < -cw)   oc |= 0x04u;
    if (cx > cw)    oc |= 0x08u;
    if (cy < -cw)   oc |= 0x10u;
    if (cy > cw)    oc |= 0x20u;
    if (cw <= 0.0f) oc |= 0x40u;
    return oc;
}

static FLOAT umd_clip_plane_dist(UINT plane, const G7_CLIP_VERT *v) {
    switch (plane) {
    case 0u: return v->clip_z;               /* near:   z >= 0 */
    case 1u: return v->clip_w - v->clip_z;   /* far:    z <= w */
    case 2u: return v->clip_w + v->clip_x;   /* left:   x >= -w */
    case 3u: return v->clip_w - v->clip_x;   /* right:  x <= w */
    case 4u: return v->clip_w + v->clip_y;   /* bottom: y >= -w */
    default: return v->clip_w - v->clip_y;   /* top:    y <= w */
    }
}

static G7_CLIP_VERT umd_clip_lerp(const G7_CLIP_VERT *a, const G7_CLIP_VERT *b, FLOAT t) {
    G7_CLIP_VERT o;
    o.clip_x = a->clip_x + (b->clip_x - a->clip_x) * t;
    o.clip_y = a->clip_y + (b->clip_y - a->clip_y) * t;
    o.clip_z = a->clip_z + (b->clip_z - a->clip_z) * t;
    o.clip_w = a->clip_w + (b->clip_w - a->clip_w) * t;
    o.r   = a->r   + (b->r   - a->r)   * t;
    o.g   = a->g   + (b->g   - a->g)   * t;
    o.b   = a->b   + (b->b   - a->b)   * t;
    o.a   = a->a   + (b->a   - a->a)   * t;
    o.u   = a->u   + (b->u   - a->u)   * t;
    o.v   = a->v   + (b->v   - a->v)   * t;
    o.fog = a->fog + (b->fog - a->fog) * t;
    o.u1  = a->u1  + (b->u1  - a->u1)  * t;
    o.v1  = a->v1  + (b->v1  - a->v1)  * t;
    return o;
}

static BOOLEAN umd_viewport_transform(const G7_VIEWPORT *vp, G7_SW_VERT *v) {
    if (!umd_is_finite_f(v->clip_x) || !umd_is_finite_f(v->clip_y) ||
        !umd_is_finite_f(v->clip_z) || !umd_is_finite_f(v->clip_w) ||
        !(v->clip_w > 1e-30f))
        return FALSE;
    FLOAT inv_w = 1.0f / v->clip_w;
    FLOAT ndc_x = v->clip_x * inv_w;
    FLOAT ndc_y = v->clip_y * inv_w;
    FLOAT ndc_z = v->clip_z * inv_w;
    if (!umd_is_finite_f(ndc_x) || !umd_is_finite_f(ndc_y) || !umd_is_finite_f(ndc_z))
        return FALSE;
    /* Direct3D 9 screen-space pixel centers lie at integer (px, py) -> [-0.5, W - 0.5]. */
    v->x = vp->x + (ndc_x + 1.0f) * (0.5f * vp->w) - 0.5f;
    v->y = vp->y + (1.0f - ndc_y) * (0.5f * vp->h) - 0.5f;
    v->z = vp->min_z + ndc_z * (vp->max_z - vp->min_z);
    v->rhw = inv_w;
    return TRUE;
}

static void umd_clip_vert_to_sw(const G7_CLIP_VERT *c, G7_SW_VERT *out) {
    umd_zero(out, sizeof(*out));
    out->clip_x = c->clip_x;
    out->clip_y = c->clip_y;
    out->clip_z = c->clip_z;
    out->clip_w = c->clip_w;
    out->r = c->r;
    out->g = c->g;
    out->b = c->b;
    out->a = c->a;
    out->u = c->u;
    out->v = c->v;
    out->fog = c->fog;
    out->u1 = c->u1;
    out->v1 = c->v1;
}

static void umd_clip_and_raster_point(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                      const G7_VIEWPORT *vp, const G7_SW_VERT *v_in) {
    UINT oc = umd_clip_outcode(v_in->clip_x, v_in->clip_y, v_in->clip_z, v_in->clip_w);
    if ((oc & 0x80u) != 0u)
        return;
    if (st->rs[D3DDDIRS_CLIPPING] && oc != 0u)
        return;
    G7_SW_VERT v = *v_in;
    if (umd_viewport_transform(vp, &v))
        umd_raster_point(rc, st, &v);
}

static void umd_clip_and_raster_line(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                     const G7_VIEWPORT *vp, const G7_SW_VERT v_in[2]) {
    UINT oc0 = umd_clip_outcode(v_in[0].clip_x, v_in[0].clip_y, v_in[0].clip_z, v_in[0].clip_w);
    UINT oc1 = umd_clip_outcode(v_in[1].clip_x, v_in[1].clip_y, v_in[1].clip_z, v_in[1].clip_w);
    if (((oc0 | oc1) & 0x80u) != 0u)
        return;
    if (st->rs[D3DDDIRS_CLIPPING]) {
        if ((oc0 & oc1) != 0u)
            return;
        G7_CLIP_VERT c0 = { v_in[0].clip_x, v_in[0].clip_y, v_in[0].clip_z, v_in[0].clip_w,
                            v_in[0].r, v_in[0].g, v_in[0].b, v_in[0].a,
                            v_in[0].u, v_in[0].v, v_in[0].fog, v_in[0].u1, v_in[0].v1 };
        G7_CLIP_VERT c1 = { v_in[1].clip_x, v_in[1].clip_y, v_in[1].clip_z, v_in[1].clip_w,
                            v_in[1].r, v_in[1].g, v_in[1].b, v_in[1].a,
                            v_in[1].u, v_in[1].v, v_in[1].fog, v_in[1].u1, v_in[1].v1 };
        FLOAT t0 = 0.0f, t1 = 1.0f;
        for (UINT plane = 0u; plane < 6u; plane++) {
            FLOAT d0 = umd_clip_plane_dist(plane, &c0);
            FLOAT d1 = umd_clip_plane_dist(plane, &c1);
            if (d0 < 0.0f && d1 < 0.0f)
                return;
            if (d0 >= 0.0f && d1 >= 0.0f)
                continue;
            FLOAT denom = d0 - d1;
            if (denom == 0.0f)
                return;
            FLOAT t = d0 / denom;
            if (d0 < 0.0f) {
                if (t > t0) t0 = t;
            } else {
                if (t < t1) t1 = t;
            }
            if (t0 > t1)
                return;
        }
        G7_CLIP_VERT p0 = umd_clip_lerp(&c0, &c1, t0);
        G7_CLIP_VERT p1 = umd_clip_lerp(&c0, &c1, t1);
        G7_SW_VERT s0, s1;
        umd_clip_vert_to_sw(&p0, &s0);
        umd_clip_vert_to_sw(&p1, &s1);
        if (umd_viewport_transform(vp, &s0) && umd_viewport_transform(vp, &s1))
            umd_raster_line(rc, st, &s0, &s1);
        return;
    }
    G7_SW_VERT s0 = v_in[0], s1 = v_in[1];
    if (umd_viewport_transform(vp, &s0) && umd_viewport_transform(vp, &s1))
        umd_raster_line(rc, st, &s0, &s1);
}

static void umd_clip_and_raster_triangle(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                         const G7_VIEWPORT *vp, const G7_SW_VERT v_in[3]) {
    G7_CLIP_VERT buf_a[10], buf_b[10];
    G7_CLIP_VERT *src = buf_a;
    G7_CLIP_VERT *dst = buf_b;
    UINT count = 3u;
    for (UINT i = 0u; i < 3u; i++) {
        src[i].clip_x = v_in[i].clip_x;
        src[i].clip_y = v_in[i].clip_y;
        src[i].clip_z = v_in[i].clip_z;
        src[i].clip_w = v_in[i].clip_w;
        src[i].r = v_in[i].r;
        src[i].g = v_in[i].g;
        src[i].b = v_in[i].b;
        src[i].a = v_in[i].a;
        src[i].u = v_in[i].u;
        src[i].v = v_in[i].v;
        src[i].fog = v_in[i].fog;
        src[i].u1 = v_in[i].u1;
        src[i].v1 = v_in[i].v1;
    }

    for (UINT plane = 0u; plane < 6u && count >= 3u; plane++) {
        UINT out_cnt = 0u;
        const G7_CLIP_VERT *prev = &src[count - 1u];
        FLOAT prev_d = umd_clip_plane_dist(plane, prev);
        BOOLEAN prev_in = (prev_d >= 0.0f) ? TRUE : FALSE;

        for (UINT i = 0u; i < count; i++) {
            const G7_CLIP_VERT *curr = &src[i];
            FLOAT curr_d = umd_clip_plane_dist(plane, curr);
            BOOLEAN curr_in = (curr_d >= 0.0f) ? TRUE : FALSE;

            if (curr_in != prev_in) {
                FLOAT denom = prev_d - curr_d;
                if (denom != 0.0f && out_cnt < 10u) {
                    FLOAT t = prev_d / denom;
                    if (t < 0.0f) t = 0.0f;
                    if (t > 1.0f) t = 1.0f;
                    dst[out_cnt++] = umd_clip_lerp(prev, curr, t);
                }
            }
            if (curr_in && out_cnt < 10u)
                dst[out_cnt++] = *curr;

            prev = curr;
            prev_d = curr_d;
            prev_in = curr_in;
        }

        G7_CLIP_VERT *tmp = src;
        src = dst;
        dst = tmp;
        count = out_cnt;
    }

    if (count < 3u)
        return;

    G7_SW_VERT v0;
    umd_clip_vert_to_sw(&src[0], &v0);
    if (!umd_viewport_transform(vp, &v0))
        return;

    for (UINT i = 1u; i + 1u < count; i++) {
        G7_SW_VERT v1, v2;
        umd_clip_vert_to_sw(&src[i], &v1);
        umd_clip_vert_to_sw(&src[i + 1u], &v2);
        if (umd_viewport_transform(vp, &v1) && umd_viewport_transform(vp, &v2))
            umd_raster_triangle(rc, st, v0, v1, v2);
    }
}
#endif

static HRESULT umd_draw_common(G7_DEVICE *dev, D3DPRIMITIVETYPE prim_type,
                               UINT prim_count, INT64 base_stream0_bytes,
                               BOOLEAN indexed, const VOID *idx_ptr, UINT idx_stride,
                               UINT idx_byte_limit, UINT start_idx_bytes,
                               INT64 non_indexed_start_vert, INT64 base_vertex) {
    if (prim_count == 0u)
        return S_OK;
    if (!dev->rt0 || dev->rt0_sub >= dev->rt0->surf_count)
        return D3DDDIERR_INVALIDCALL;

    /* Honestly reject unsupported active pipeline states. */
#ifdef G7_LAB_PS20
    UINT z_enable = dev->state.rs[D3DDDIRS_ZENABLE];
    if (z_enable != D3DZB_FALSE && z_enable != D3DZB_TRUE)
        return D3DDDIERR_NOTAVAILABLE;
    if (dev->state.rs[D3DDDIRS_CLIPPLANEENABLE] != 0u ||
        dev->state.rs[D3DDDIRS_POINTSPRITEENABLE] != 0u)
        return D3DDDIERR_NOTAVAILABLE;
#else
    if (dev->state.rs[D3DDDIRS_ZENABLE] != D3DZB_FALSE)
        return D3DDDIERR_NOTAVAILABLE;
#endif
    if (!umd_stages_supported(&dev->state)) return D3DDDIERR_NOTAVAILABLE;

    G7_VLAYOUT vl;
    if (!umd_resolve_vlayout(&dev->state, &vl))
        return D3DDDIERR_NOTAVAILABLE;

#ifdef G7_LAB_PS20
    if (!vl.use_vs && vl.is_clip_space) {
        if (dev->state.rs[D3DDDIRS_LIGHTING] != 0u ||
            dev->state.rs[D3DDDIRS_VERTEXBLEND] != D3DVBF_DISABLE ||
            dev->state.rs[D3DDDIRS_INDEXEDVERTEXBLENDENABLE] != 0u ||
            (dev->state.rs[D3DDDIRS_FOGENABLE] != 0u &&
             dev->state.rs[D3DDDIRS_FOGVERTEXMODE] != D3DFOG_NONE))
            return D3DDDIERR_NOTAVAILABLE;
        for (UINT s = 0u; s < G7_TEXTURE_INPUTS; s++) {
            if (!dev->state.ps && dev->state.tss[s][D3DDDITSS_COLOROP] == D3DTOP_DISABLE)
                break;
            if (dev->state.tss[s][D3DDDITSS_TEXTURETRANSFORMFLAGS] != D3DTTFF_DISABLE)
                return D3DDDIERR_NOTAVAILABLE;
        }
    }
#endif

    G7_MAPPED_SUBRES rt_map;
    HRESULT hr = umd_map_subres(dev, dev->rt0, dev->rt0_sub, FALSE, FALSE, &rt_map);
    if (FAILED(hr))
        return hr;

    G7_RASTER_CTX rc;
    umd_zero(&rc, sizeof(rc));
    rc.rt_ptr = (UINT8 *)rt_map.ptr;
    rc.rt_pitch = rt_map.pitch;
    rc.rt_width = rt_map.width;
    rc.rt_height = rt_map.height;
    rc.rt_is_xrgb = (dev->rt0->format == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE;
    rc.clip = (RECT){ 0, 0, (LONG)rt_map.width, (LONG)rt_map.height };

    if (dev->state.has_viewport) {
        RECT vp = {
            (LONG)dev->state.viewport.X,
            (LONG)dev->state.viewport.Y,
            (LONG)(dev->state.viewport.X + dev->state.viewport.Width),
            (LONG)(dev->state.viewport.Y + dev->state.viewport.Height),
        };
        if (!umd_clip_rect(vp, 0, 0, (LONG)rt_map.width, (LONG)rt_map.height, &rc.clip)) {
            umd_unmap_subres(dev, &rt_map);
            return S_OK;
        }
    }
    if (dev->state.rs[D3DDDIRS_SCISSORTESTENABLE] && dev->state.has_scissor) {
        if (!umd_clip_rect(dev->state.scissor, rc.clip.left, rc.clip.top,
                           rc.clip.right, rc.clip.bottom, &rc.clip)) {
            umd_unmap_subres(dev, &rt_map);
            return S_OK;
        }
    }

#ifdef G7_LAB_PS20
    G7_VIEWPORT vp_xform;
    if (dev->state.has_viewport) {
        vp_xform.x = (FLOAT)dev->state.viewport.X;
        vp_xform.y = (FLOAT)dev->state.viewport.Y;
        vp_xform.w = (FLOAT)dev->state.viewport.Width;
        vp_xform.h = (FLOAT)dev->state.viewport.Height;
    } else {
        vp_xform.x = 0.0f;
        vp_xform.y = 0.0f;
        vp_xform.w = (FLOAT)rt_map.width;
        vp_xform.h = (FLOAT)rt_map.height;
    }
    vp_xform.min_z = dev->state.min_z;
    vp_xform.max_z = dev->state.max_z;
    G7_MAPPED_SUBRES ds_map = {0};
#endif
    G7_MAPPED_SUBRES maps[G7_TEXTURE_INPUTS] = {0};
    for (UINT i = 0; i < G7_TEXTURE_INPUTS; ++i) {
        G7_RESOURCE *tex = dev->state.textures[i];
        if (!tex) continue;
        G7_TEX_VIEW *view = &rc.tex[i];
        if (i && tex == dev->state.textures[0]) {
            *view = rc.tex[0];
        } else {
            hr = (tex == dev->rt0 || !tex->surf_count) ? D3DDDIERR_INVALIDCALL :
                 umd_map_subres(dev, tex, 0u, TRUE, FALSE, &maps[i]);
            if (FAILED(hr)) goto release_maps;
            view->tex_ptr = (const UINT8 *)maps[i].ptr;
            view->tex_pitch = maps[i].pitch;
            view->tex_width = maps[i].width;
            view->tex_height = maps[i].height;
            view->tex_is_xrgb = tex->format == D3DDDIFMT_X8R8G8B8;
        }
        view->stage = i;
        rc.textured = TRUE;
    }

#ifdef G7_LAB_PS20
    if (dev->ds && dev->ds_sub < dev->ds->surf_count && dev->ds->is_depth_stencil) {
        BOOLEAN want_z = (z_enable == D3DZB_TRUE) ? TRUE : FALSE;
        BOOLEAN has_s = umd_depth_has_stencil(dev->ds->format);
        BOOLEAN want_s = (dev->state.rs[D3DDDIRS_STENCILENABLE] != 0u && has_s) ? TRUE : FALSE;
        if (want_z || want_s) {
            hr = umd_map_subres(dev, dev->ds, dev->ds_sub, FALSE, FALSE, &ds_map);
            if (FAILED(hr)) goto release_maps;
            rc.ds_ptr = (UINT8 *)ds_map.ptr;
            rc.ds_pitch = ds_map.pitch;
            rc.ds_width = ds_map.width;
            rc.ds_height = ds_map.height;
            rc.ds_format = dev->ds->format;
            rc.ds_has_stencil = has_s;
            rc.use_z = want_z;
            rc.use_stencil = want_s;
        }
    }
#endif

    UINT num_verts = 0u;
    switch (prim_type) {
    case D3DPT_POINTLIST:     num_verts = prim_count; break;
    case D3DPT_LINELIST:      num_verts = prim_count * 2u; break;
    case D3DPT_LINESTRIP:     num_verts = prim_count + 1u; break;
    case D3DPT_TRIANGLELIST:  num_verts = prim_count * 3u; break;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN:   num_verts = prim_count + 2u; break;
    default:
        hr = E_INVALIDARG;
        goto release_maps;
    }

    if (indexed) {
        if (!idx_ptr || (idx_stride != 2u && idx_stride != 4u)) {
            hr = E_INVALIDARG;
            goto release_maps;
        }
        if (idx_byte_limit != 0u &&
            ((UINT64)start_idx_bytes + (UINT64)num_verts * (UINT64)idx_stride >
             (UINT64)idx_byte_limit)) {
            hr = E_INVALIDARG;
            goto release_maps;
        }
    }

    hr = S_OK;
#ifdef G7_LAB_PS20
    G7_RUNS *queue = NULL;
    vl.defer_sm2 = vl.use_vs && !rc.use_z && !rc.use_stencil &&
                   (prim_type == D3DPT_TRIANGLELIST || prim_type == D3DPT_TRIANGLESTRIP ||
                    prim_type == D3DPT_TRIANGLEFAN) && umd_sm2_pair(&dev->state, &rc);
#endif
    for (UINT p = 0u; p < prim_count; p++) {
        UINT local_idx[3] = { 0u, 0u, 0u };
        UINT n_emit = 0u;
        switch (prim_type) {
        case D3DPT_POINTLIST:
            local_idx[0] = p;
            n_emit = 1u;
            break;
        case D3DPT_LINELIST:
            local_idx[0] = p * 2u;
            local_idx[1] = p * 2u + 1u;
            n_emit = 2u;
            break;
        case D3DPT_LINESTRIP:
            local_idx[0] = p;
            local_idx[1] = p + 1u;
            n_emit = 2u;
            break;
        case D3DPT_TRIANGLELIST:
            local_idx[0] = p * 3u;
            local_idx[1] = p * 3u + 1u;
            local_idx[2] = p * 3u + 2u;
            n_emit = 3u;
            break;
        case D3DPT_TRIANGLESTRIP:
            if ((p & 1u) == 0u) {
                local_idx[0] = p;
                local_idx[1] = p + 1u;
                local_idx[2] = p + 2u;
            } else {
                local_idx[0] = p + 1u;
                local_idx[1] = p;
                local_idx[2] = p + 2u;
            }
            n_emit = 3u;
            break;
        case D3DPT_TRIANGLEFAN:
            local_idx[0] = 0u;
            local_idx[1] = p + 1u;
            local_idx[2] = p + 2u;
            n_emit = 3u;
            break;
        default:
            hr = E_INVALIDARG;
            break;
        }
        if (FAILED(hr))
            break;

        G7_SW_VERT v[3];
        for (UINT k = 0u; k < n_emit; k++) {
            INT64 vi;
            if (indexed) {
                const UINT8 *ip = (const UINT8 *)idx_ptr + (SIZE_T)start_idx_bytes +
                                  (SIZE_T)local_idx[k] * (SIZE_T)idx_stride;
                if (idx_stride == 2u) {
                    UINT16 i16 = 0u;
                    umd_copy(&i16, ip, 2u);
                    vi = base_vertex + (INT64)i16;
                } else {
                    UINT32 i32 = 0u;
                    umd_copy(&i32, ip, 4u);
                    vi = base_vertex + (INT64)i32;
                }
            } else {
                vi = non_indexed_start_vert + (INT64)local_idx[k];
            }
            if (!umd_fetch_vertex(&dev->state, &vl, base_stream0_bytes, vi, &v[k])) {
                hr = D3DDDIERR_INVALIDCALL;
                break;
            }
        }
        if (FAILED(hr))
            break;

#ifdef G7_LAB_PS20
        if (vl.is_clip_space) {
            if (vl.defer_sm2) {
                if (umd_queue_triangle(dev, &rc, &queue, v)) continue;
                umd_finish_runs(dev, &rc, queue);
                for (UINT i = 0; i < 3; ++i) umd_sm2_fallback(&v[i], rc.sm2_program);
            }
            if (n_emit == 1u) {
                umd_clip_and_raster_point(&rc, &dev->state, &vp_xform, &v[0]);
            } else if (n_emit == 2u) {
                umd_clip_and_raster_line(&rc, &dev->state, &vp_xform, v);
            } else {
                UINT oc0 = umd_clip_outcode(v[0].clip_x, v[0].clip_y, v[0].clip_z, v[0].clip_w);
                UINT oc1 = umd_clip_outcode(v[1].clip_x, v[1].clip_y, v[1].clip_z, v[1].clip_w);
                UINT oc2 = umd_clip_outcode(v[2].clip_x, v[2].clip_y, v[2].clip_z, v[2].clip_w);
                if (((oc0 | oc1 | oc2) & 0x80u) != 0u)
                    continue;
                if (dev->state.rs[D3DDDIRS_CLIPPING] && (oc0 & oc1 & oc2) != 0u)
                    continue;
                if ((oc0 | oc1 | oc2) == 0u) {
                    if (!umd_viewport_transform(&vp_xform, &v[0]) ||
                        !umd_viewport_transform(&vp_xform, &v[1]) ||
                        !umd_viewport_transform(&vp_xform, &v[2]))
                        continue;
                    if (!vl.use_vs && !rc.use_z && !rc.use_stencil && umd_queue_triangle(dev, &rc, &queue, v))
                        continue;
                    umd_finish_runs(dev, &rc, queue);
                    umd_raster_triangle(&rc, &dev->state, v[0], v[1], v[2]);
                } else {
                    umd_finish_runs(dev, &rc, queue);
                    if (dev->state.rs[D3DDDIRS_CLIPPING]) {
                        umd_clip_and_raster_triangle(&rc, &dev->state, &vp_xform, v);
                    } else if (umd_viewport_transform(&vp_xform, &v[0]) &&
                               umd_viewport_transform(&vp_xform, &v[1]) &&
                               umd_viewport_transform(&vp_xform, &v[2])) {
                        umd_raster_triangle(&rc, &dev->state, v[0], v[1], v[2]);
                    }
                }
            }
            continue;
        }
#endif

        if (n_emit == 1u)
            umd_raster_point(&rc, &dev->state, &v[0]);
        else if (n_emit == 2u)
            umd_raster_line(&rc, &dev->state, &v[0], &v[1]);
        else {
#ifdef G7_LAB_PS20
            if (!rc.use_z && !rc.use_stencil && umd_queue_triangle(dev, &rc, &queue, v)) continue;
            umd_finish_runs(dev, &rc, queue);
#endif
            umd_raster_triangle(&rc, &dev->state, v[0], v[1], v[2]);
        }
    }
#ifdef G7_LAB_PS20
    umd_finish_runs(dev, &rc, queue);
    umd_free(queue);
#endif

release_maps:
#ifdef G7_LAB_PS20
    umd_unmap_subres(dev, &ds_map);
#endif
    for (UINT i = G7_TEXTURE_INPUTS; i; --i) umd_unmap_subres(dev, &maps[i - 1]);
    umd_unmap_subres(dev, &rt_map);
    return hr;
}

static HRESULT APIENTRY G7UmdDrawPrimitive(HANDLE hDevice,
                                           CONST D3DDDIARG_DRAWPRIMITIVE *pData,
                                           CONST UINT *pFlagBuffer) {
    (void)pFlagBuffer;
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    return umd_draw_common(dev, pData->PrimitiveType, pData->PrimitiveCount,
                           0, FALSE, NULL, 0u, 0u, 0u, (INT64)pData->VStart, 0);
}

static HRESULT APIENTRY G7UmdDrawPrimitive2(HANDLE hDevice,
                                            CONST D3DDDIARG_DRAWPRIMITIVE2 *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    return umd_draw_common(dev, pData->PrimitiveType, pData->PrimitiveCount,
                           (INT64)pData->FirstVertexOffset, FALSE, NULL, 0u, 0u, 0u, 0, 0);
}

static HRESULT APIENTRY G7UmdDrawIndexedPrimitive(HANDLE hDevice,
                                                  CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    const VOID *idx_ptr = NULL;
    UINT idx_limit = 0u;
    UINT stride = dev->state.indices.stride;
    if (dev->state.indices.is_um) {
        idx_ptr = dev->state.indices.um_ptr;
    } else if (dev->state.indices.ib) {
        idx_ptr = dev->state.indices.ib->subs[0].sys_ptr;
        idx_limit = dev->state.indices.ib->subs[0].byte_size;
    }
    if (!idx_ptr || (stride != 2u && stride != 4u))
        return D3DDDIERR_INVALIDCALL;

    return umd_draw_common(dev, pData->PrimitiveType, pData->PrimitiveCount,
                           0, TRUE, idx_ptr, stride, idx_limit,
                           pData->StartIndex * stride, 0, (INT64)pData->BaseVertexIndex);
}

static HRESULT APIENTRY G7UmdDrawIndexedPrimitive2(HANDLE hDevice,
                                                   CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *pData,
                                                   UINT IndicesSize,
                                                   CONST VOID *pIndexBuffer,
                                                   CONST UINT *pFlagBuffer) {
    (void)pFlagBuffer;
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !pIndexBuffer)
        return E_INVALIDARG;
    if (IndicesSize != 2u && IndicesSize != 4u)
        return E_INVALIDARG;

    return umd_draw_common(dev, pData->PrimitiveType, pData->PrimitiveCount,
                           (INT64)pData->BaseVertexOffset, TRUE, pIndexBuffer,
                           IndicesSize, 0u, pData->StartIndexOffset, 0, 0);
}

/* ---- Event Queries ---- */

static HRESULT APIENTRY G7UmdCreateQuery(HANDLE hDevice, D3DDDIARG_CREATEQUERY *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    if (pData->QueryType != D3DDDIQUERYTYPE_EVENT)
        return D3DDDIERR_NOTAVAILABLE;

    G7_QUERY *q = (G7_QUERY *)umd_alloc(sizeof(*q));
    if (!q)
        return E_OUTOFMEMORY;
    q->magic = G7_MAGIC_QUERY;
    q->type = pData->QueryType;
    q->signaled = FALSE;
    q->next = dev->queries;
    dev->queries = q;
    pData->hQuery = (HANDLE)q;
    return S_OK;
}

static HRESULT APIENTRY G7UmdDestroyQuery(HANDLE hDevice, CONST HANDLE hQuery) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;
    if (!hQuery)
        return S_OK;

    G7_QUERY **pp = &dev->queries;
    while (*pp) {
        if ((HANDLE)(*pp) == hQuery && (*pp)->magic == G7_MAGIC_QUERY) {
            G7_QUERY *q = *pp;
            *pp = q->next;
            q->magic = 0u;
            umd_free(q);
            return S_OK;
        }
        pp = &(*pp)->next;
    }
    return D3DDDIERR_INVALIDHANDLE;
}

static HRESULT APIENTRY G7UmdIssueQuery(HANDLE hDevice, CONST D3DDDIARG_ISSUEQUERY *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_QUERY *q = umd_find_query(dev, pData->hQuery);
    if (!q)
        return D3DDDIERR_INVALIDHANDLE;
    if (pData->Flags.End)
        q->signaled = TRUE;
    return S_OK;
}

static HRESULT APIENTRY G7UmdGetQueryData(HANDLE hDevice, CONST D3DDDIARG_GETQUERYDATA *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || !pData->pData)
        return E_INVALIDARG;
    G7_QUERY *q = umd_find_query(dev, pData->hQuery);
    if (!q)
        return D3DDDIERR_INVALIDHANDLE;
    *(BOOL *)pData->pData = q->signaled ? TRUE : FALSE;
    return S_OK;
}

/* ---- State Blocks ---- */

static HRESULT APIENTRY G7UmdStateSet(HANDLE hDevice, D3DDDIARG_STATESET *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;

    switch (pData->Operation) {
    case G7_STATESET_BEGIN:
    case G7_STATESET_CREATE: {
        G7_STATEBLOCK *sb = (G7_STATEBLOCK *)umd_alloc(sizeof(*sb));
        if (!sb)
            return E_OUTOFMEMORY;
        sb->magic = G7_MAGIC_STATEBLOCK;
        sb->type = pData->StateBlockType;
        umd_copy(&sb->state, &dev->state, sizeof(dev->state));
        sb->next = dev->stateblocks;
        dev->stateblocks = sb;
        pData->hStateSet = (HANDLE)sb;
        if (pData->Operation == G7_STATESET_BEGIN) {
            dev->recording_sb = TRUE;
            dev->active_sb = sb;
        }
        return S_OK;
    }
    case G7_STATESET_END:
        dev->recording_sb = FALSE;
        dev->active_sb = NULL;
        return S_OK;
    case G7_STATESET_CAPTURE: {
        G7_STATEBLOCK *sb = umd_find_stateblock(dev, pData->hStateSet);
        if (!sb)
            return D3DDDIERR_INVALIDHANDLE;
        umd_copy(&sb->state, &dev->state, sizeof(dev->state));
        return S_OK;
    }
    case G7_STATESET_EXECUTE: {
        G7_STATEBLOCK *sb = umd_find_stateblock(dev, pData->hStateSet);
        if (!sb)
            return D3DDDIERR_INVALIDHANDLE;
        umd_copy(&dev->state, &sb->state, sizeof(dev->state));
        return S_OK;
    }
    case G7_STATESET_DELETE: {
        G7_STATEBLOCK **pp = &dev->stateblocks;
        while (*pp) {
            if ((HANDLE)(*pp) == pData->hStateSet && (*pp)->magic == G7_MAGIC_STATEBLOCK) {
                G7_STATEBLOCK *sb = *pp;
                *pp = sb->next;
                if (dev->active_sb == sb) {
                    dev->recording_sb = FALSE;
                    dev->active_sb = NULL;
                }
                sb->magic = 0u;
                umd_free(sb);
                return S_OK;
            }
            pp = &(*pp)->next;
        }
        return D3DDDIERR_INVALIDHANDLE;
    }
    default:
        return E_INVALIDARG;
    }
}
