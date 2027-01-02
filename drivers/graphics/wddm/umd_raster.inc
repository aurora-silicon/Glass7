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
    st->rs[D3DDDIRS_SPECULARENABLE] = FALSE;
    st->rs[D3DDDIRS_SRGBWRITEENABLE] = FALSE;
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
#ifdef G7_LAB_PS20
        st->tss[s][D3DDDITSS_MAXMIPLEVEL] = 0u;
        st->tss[s][D3DDDITSS_SRGBTEXTURE] = 0u;
#endif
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
    if (pData->RenderTargetIndex != 0u) {
#ifdef G7_LAB_PS20
        return pData->hRenderTarget ? D3DDDIERR_NOTAVAILABLE : S_OK;
#else
        return D3DDDIERR_NOTAVAILABLE;
#endif
    }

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
#define G7_TEXTURE_INPUTS G7_MAX_TEX_STAGES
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
            pElements[i].Type != D3DDECLTYPE_UBYTE4 &&
            pElements[i].Type != D3DDECLTYPE_UBYTE4N &&
            pElements[i].Type != D3DDECLTYPE_SHORT2N &&
            pElements[i].Type != D3DDECLTYPE_SHORT4N &&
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
    if (pData->Size > UMD_SM2_MAX_WORDS * sizeof(UINT))
        return D3DDDIERR_NOTAVAILABLE;

    G7_VERTEX_SHADER *vs = (G7_VERTEX_SHADER *)umd_alloc(sizeof(*vs));
    if (!vs)
        return E_OUTOFMEMORY;

    UINT words = pData->Size / sizeof(UINT);
    vs->magic = G7_MAGIC_VSHADER;
    vs->raw_code = (UINT32 *)umd_alloc(pData->Size);
    if (!vs->raw_code) {
        vs->magic = 0u;
        umd_free(vs);
        return E_OUTOFMEMORY;
    }
    umd_copy(vs->raw_code, pCode, pData->Size);
    vs->raw_words = words;
    umd_r3d_sha256((const UINT8 *)pCode, pData->Size, vs->sha256);

    UINT vs_ver = pCode[0];
    UINT vs_maj = (vs_ver >> 8u) & 0xFFu;
    UINT vs_min = vs_ver & 0xFFu;
    BOOLEAN is_r3d_vs = (vs_ver == (UINT)D3DVS_VERSION(3u, 0u)) ? TRUE : FALSE;
#ifdef G7_ENABLE_SM3_CAPS
    if ((vs_ver & 0xFFFF0000u) == 0xFFFE0000u && vs_maj == 2u && vs_min > 0u)
        is_r3d_vs = TRUE;
#else
    (void)vs_maj;
    (void)vs_min;
#endif
    if (is_r3d_vs) {
        if ((dev->r3d.caps & G7_3D_CAP_SM3_DYNAMIC) == 0u ||
            !umd_r3d_validate_sm3_bytecode(pCode, words, TRUE)) {
            umd_free(vs->raw_code);
            vs->magic = 0u;
            umd_free(vs);
            return D3DDDIERR_NOTAVAILABLE;
        }
        vs->is_sm3 = TRUE;
    } else if (!umd_sm2_compile(pCode, words, G7_SM2_STAGE_VS,
                                &vs->program, NULL, NULL)) {
        umd_free(vs->raw_code);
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
            if (vs->raw_code)
                umd_free(vs->raw_code);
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

static HRESULT APIENTRY G7UmdSetVertexShaderConstI(HANDLE hDevice,
                                                   CONST D3DDDIARG_SETVERTEXSHADERCONSTI *pData,
                                                   CONST INT *pDataBuf) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || pData->Register > 16u || pData->Count > 16u - pData->Register ||
        (pData->Count != 0u && !pDataBuf))
        return E_INVALIDARG;
    if (pData->Count != 0u) {
        G7_PIPELINE_STATE *st = umd_edit_state(dev);
        umd_copy(st->vs_const_i[pData->Register], pDataBuf,
                 (SIZE_T)pData->Count * sizeof(st->vs_const_i[0]));
    }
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
    if (data->CodeSize > UMD_SM2_MAX_WORDS * sizeof(UINT))
        return D3DDDIERR_NOTAVAILABLE;
    G7_PIXEL_SHADER *ps = umd_alloc(sizeof(*ps));
    if (!ps)
        return E_OUTOFMEMORY;
    UINT words = data->CodeSize / sizeof(UINT);
    ps->raw_code = (UINT32 *)umd_alloc(data->CodeSize);
    if (!ps->raw_code) {
        umd_free(ps);
        return E_OUTOFMEMORY;
    }
    umd_copy(ps->raw_code, code, data->CodeSize);
    ps->raw_words = words;
    umd_r3d_sha256((const UINT8 *)code, data->CodeSize, ps->sha256);
    UINT ps_ver = code[0];
    UINT ps_maj = (ps_ver >> 8u) & 0xFFu;
    UINT ps_min = ps_ver & 0xFFu;
    BOOLEAN is_r3d_ps = (ps_ver == (UINT)D3DPS_VERSION(3u, 0u)) ? TRUE : FALSE;
#ifdef G7_ENABLE_SM3_CAPS
    if ((ps_ver & 0xFFFF0000u) == 0xFFFF0000u && ps_maj == 2u && ps_min > 0u)
        is_r3d_ps = TRUE;
#else
    (void)ps_maj;
    (void)ps_min;
#endif
    if (is_r3d_ps) {
        if ((dev->r3d.caps & G7_3D_CAP_SM3_DYNAMIC) == 0u ||
            !umd_r3d_validate_sm3_bytecode(code, words, FALSE)) {
            umd_free(ps->raw_code);
            umd_free(ps);
            return D3DDDIERR_NOTAVAILABLE;
        }
        ps->is_sm3 = TRUE;
    } else if (!umd_sm2_compile(code, words, G7_SM2_STAGE_PS,
                                &ps->program, NULL, NULL)) {
        umd_free(ps->raw_code);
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
#ifdef G7_LAB_PS20
    UINT max_c = (dev && (dev->r3d.caps & G7_3D_CAP_SM3_DYNAMIC) != 0u) ? G7_MAX_PS_CONSTS : 32u;
#else
    UINT max_c = 32u;
#endif
    if (!dev || !data || data->Register > max_c || data->Count > max_c - data->Register ||
        (data->Count != 0u && !values))
        return E_INVALIDARG;
    if (data->Count != 0u) {
        G7_PIPELINE_STATE *st = umd_edit_state(dev);
        umd_copy(st->ps_constants[data->Register], values, data->Count * sizeof(st->ps_constants[0]));
    }
    return S_OK;
}

#ifdef G7_LAB_PS20
static HRESULT APIENTRY G7UmdSetPixelShaderConstI(HANDLE hDevice,
                                                  CONST D3DDDIARG_SETPIXELSHADERCONSTI *pData,
                                                  CONST INT *pDataBuf) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || pData->Register > 16u || pData->Count > 16u - pData->Register ||
        (pData->Count != 0u && !pDataBuf))
        return E_INVALIDARG;
    if (pData->Count != 0u) {
        G7_PIPELINE_STATE *st = umd_edit_state(dev);
        umd_copy(st->ps_const_i[pData->Register], pDataBuf,
                 (SIZE_T)pData->Count * sizeof(st->ps_const_i[0]));
    }
    return S_OK;
}

static HRESULT APIENTRY G7UmdSetPixelShaderConstB(HANDLE hDevice,
                                                  CONST D3DDDIARG_SETPIXELSHADERCONSTB *pData,
                                                  CONST BOOL *pDataBuf) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData || pData->Register > 16u || pData->Count > 16u - pData->Register ||
        (pData->Count != 0u && !pDataBuf))
        return E_INVALIDARG;
    if (pData->Count != 0u) {
        G7_PIPELINE_STATE *st = umd_edit_state(dev);
        umd_copy(&st->ps_bool[pData->Register], pDataBuf,
                 (SIZE_T)pData->Count * sizeof(BOOL));
    }
    return S_OK;
}
#endif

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
#ifdef G7_LAB_PS20
    if (ps->raw_code)
        umd_free(ps->raw_code);
#endif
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

/* Under G7_LAB_PS20, interpolate all 4 components (x, y, z, w) per texcoord stage
 * so dwmcore.dll 8-tap blur (.zw unpack), cube/volume 3D coords, and texldp work.
 * Regular PS20=0 builds keep 2 components per stage. */
#ifdef G7_LAB_PS20
#define G7_UV_COMPONENTS (4u * G7_TEXTURE_INPUTS)
_Static_assert(G7_UV_COMPONENTS == UMD_SM2_TEX_COMPONENTS,
               "G7_UV_COMPONENTS must match UMD_SM2_TEX_COMPONENTS");
#else
#define G7_UV_COMPONENTS (2u * G7_TEXTURE_INPUTS)
#endif

typedef struct { FLOAT c[G7_UV_COMPONENTS]; } G7_UV_SET;

typedef struct {
    FLOAT x, y, z, rhw;
    FLOAT r, g, b, a;
#ifdef G7_LAB_PS20
    FLOAT sr, sg, sb, sa;
#endif
    FLOAT fog;
    G7_UV_SET uv;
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

#ifdef G7_LAB_PS20
    BOOLEAN has_specular;
    UINT    spec_stream, spec_offset;
    UCHAR   spec_type;
#endif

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
            if (!vs->program.info.vs_dcls[r].present)
                continue;
            for (UINT i = 0u; i < elem_count; i++) {
                if (elems[i].usage == vs->program.info.vs_dcls[r].usage &&
                    elems[i].usage_index == vs->program.info.vs_dcls[r].usage_index) {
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
#ifdef G7_LAB_PS20
            } else if (e->usage == D3DDECLUSAGE_COLOR && e->usage_index == 1u) {
                if (e->type == D3DDECLTYPE_D3DCOLOR || e->type == D3DDECLTYPE_FLOAT4 ||
                    e->type == D3DDECLTYPE_FLOAT3) {
                    out->has_specular = TRUE;
                    out->spec_stream = e->stream;
                    out->spec_offset = e->offset;
                    out->spec_type = e->type;
                }
#endif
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
        if (st->fvf & D3DFVF_SPECULAR) {
#ifdef G7_LAB_PS20
            out->has_specular = TRUE;
            out->spec_stream = 0u;
            out->spec_offset = off;
            out->spec_type = D3DDECLTYPE_D3DCOLOR;
#endif
            off += 4u;
        }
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
    case D3DDECLTYPE_UBYTE4:
    case D3DDECLTYPE_UBYTE4N:
    case D3DDECLTYPE_SHORT2N:
    case D3DDECLTYPE_SHORT2:   return 4u;
    case D3DDECLTYPE_SHORT4N:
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
    case D3DDECLTYPE_UBYTE4:
    case D3DDECLTYPE_UBYTE4N: {
        FLOAT scale = type == D3DDECLTYPE_UBYTE4N ? (1.0f / 255.0f) : 1.0f;
        for (UINT i = 0; i < 4; ++i) out[i] = p[i] * scale;
        return TRUE;
    }
    case D3DDECLTYPE_SHORT2:
    case D3DDECLTYPE_SHORT4:
    case D3DDECLTYPE_SHORT2N:
    case D3DDECLTYPE_SHORT4N: {
        BOOLEAN norm = type == D3DDECLTYPE_SHORT2N || type == D3DDECLTYPE_SHORT4N;
        INT16 packed[4];
        umd_copy(packed, p, sz);
        for (UINT i = 0; i < sz / sizeof(INT16); ++i) {
            INT16 n = packed[i];
            out[i] = !norm ? (FLOAT)n : n == -32768 ? -1.0f : (FLOAT)n / 32767.0f;
        }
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
#ifdef G7_LAB_PS20
    out->sa = 1.0f;
    for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i)
        out->uv.c[4u * i + 3u] = 1.0f;
#endif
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
        if (!umd_sm2_exec_vs(&st->vs->program, st->vs_constants, st->vs_bool, vs_in, &vs_out))
            return FALSE;

        out->clip_x = vs_out.pos[0];
        out->clip_y = vs_out.pos[1];
        out->clip_z = vs_out.pos[2];
        out->clip_w = vs_out.pos[3];
        out->r = umd_clamp01(vs_out.color[0]);
        out->g = umd_clamp01(vs_out.color[1]);
        out->b = umd_clamp01(vs_out.color[2]);
        out->a = umd_clamp01(vs_out.color[3]);
        out->sr = umd_clamp01(vs_out.color1[0]);
        out->sg = umd_clamp01(vs_out.color1[1]);
        out->sb = umd_clamp01(vs_out.color1[2]);
        out->sa = umd_clamp01(vs_out.color1[3]);
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            out->uv.c[4u * i + 0u] = vs_out.tex[i][0];
            out->uv.c[4u * i + 1u] = vs_out.tex[i][1];
            out->uv.c[4u * i + 2u] = vs_out.tex[i][2];
            out->uv.c[4u * i + 3u] = vs_out.tex[i][3];
        }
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

#ifdef G7_LAB_PS20
    /* Specular color */
    if (vl->has_specular) {
        UINT s = vl->spec_stream;
        UINT stride = st->streams[s].stride;
        if (stride == 0u)
            return FALSE;
        INT64 boff = (s == 0u ? base_stream0_bytes : 0) + vert_idx * (INT64)stride +
                     (INT64)vl->spec_offset;
        const UINT8 *p = NULL;
        if (!umd_stream_ptr(st, s, boff, umd_decl_type_size(vl->spec_type), &p))
            return FALSE;
        if (vl->spec_type == D3DDECLTYPE_D3DCOLOR) {
            UINT32 argb = 0u;
            umd_copy(&argb, p, 4u);
            out->sa = (FLOAT)((argb >> 24u) & 0xFFu) * (1.0f / 255.0f);
            out->sr = (FLOAT)((argb >> 16u) & 0xFFu) * (1.0f / 255.0f);
            out->sg = (FLOAT)((argb >> 8u) & 0xFFu) * (1.0f / 255.0f);
            out->sb = (FLOAT)(argb & 0xFFu) * (1.0f / 255.0f);
        } else {
            FLOAT c[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            umd_copy(c, p, umd_decl_type_size(vl->spec_type));
            out->sr = umd_clamp01(c[0]);
            out->sg = umd_clamp01(c[1]);
            out->sb = umd_clamp01(c[2]);
            out->sa = umd_clamp01(c[3]);
        }
    }
#endif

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
#ifdef G7_LAB_PS20
        out->uv.c[4u * i + 0u] = t[0];
        out->uv.c[4u * i + 1u] = t[1];
        out->uv.c[4u * i + 2u] = t[2];
        out->uv.c[4u * i + 3u] = t[3];
#else
        out->uv.c[2*i] = t[0];
        out->uv.c[2*i+1] = t[1];
#endif
    }

    return TRUE;
}

#ifdef G7_LAB_PS20
typedef struct {
    const UINT8 *ptr;
    UINT         pitch;
    UINT         slice_pitch;
    UINT         width;
    UINT         height;
    UINT         depth;
} G7_TEX_MIP;

typedef struct {
    const G7_TEX_MIP *subs;
    G7_TEX_MIP        sub0;
    UINT              surf_count;
    UINT              mip_levels;
    D3DDDIFORMAT      format;
    BOOLEAN           is_cubemap;
    BOOLEAN           is_volume;
    BOOLEAN           is_srgb_fmt;
    UINT              stage;
    UINT8             fast_mode;   /* 0=generic, 1=fast_point, 2=fast_linear */
    UINT8             fast_addr_u; /* 0=clamp, 1=wrap */
    UINT8             fast_addr_v; /* 0=clamp, 1=wrap */
    BOOLEAN           fast_xrgb;
} G7_TEX_VIEW;
#else
typedef struct {
    const UINT8 *tex_ptr;
    UINT    tex_pitch;
    UINT    tex_width;
    UINT    tex_height;
    BOOLEAN tex_is_xrgb;
    UINT stage;
} G7_TEX_VIEW;
#endif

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
    G7_DEVICE   *dev;
    UINT8        tc_mask;
    BOOLEAN      ps_need_derivs;
    BOOLEAN      ff_need_derivs;
    BOOLEAN      need_specular;
    BOOLEAN      ps_need_v0;
    BOOLEAN      has_ps_eff_consts;
    BOOLEAN      fast_write; /* !srgb_write && !fog && !alpha_test && !use_z && !use_stencil && mask==0xF */
    UINT8        fast_blend; /* 0=opaque, 1=premul(ONE,INVSRCALPHA,ADD), 2=straight(SRCALPHA,INVSRCALPHA,ADD), 3=generic */
    FLOAT        ps_eff_consts[UMD_SM2_MAX_PS_CONSTS][4];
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
/* ---- PS20=1 FL 9_1 Texture Sampler (2D, Cube, Volume, Mipmaps, DXT1-5, SNORM, sRGB) ----
 *
 * Failure modes & invariants:
 * - Default package stability: gated strictly under G7_LAB_PS20.
 * - Texel center offset: linear maps x = u * dim - 0.5 so texel centers
 *   (i + 0.5) / dim hit exact integer i with zero blur.
 * - Edge addressing: resolves U, V, W independently across WRAP, MIRROR,
 *   CLAMP, and BORDER with per-tap border membership. Cube faces clamp to [0,1].
 * - Invalid coordinates: NaN / +/-Inf never reach integer casts; cube (0,0,0)
 *   falls back deterministically to face 0 at (0.5, 0.5).
 * - Formats: X8R8G8B8, A8R8G8B8, L8, A8, V8U8, Q8W8V8U8, V16U16 (snorm -128/-32768
 *   -> -1.0 without negating INT_MIN), DXT1 (4-color & 3-color+alpha), DXT2/3, DXT4/5.
 * - sRGB read: applied to RGB per fetched texel before filtering/blending when
 *   D3DDDITSS_SRGBTEXTURE != 0 on sRGB-capable formats; alpha stays linear.
 * - Mipmaps & anisotropy: respects MAXMIPLEVEL, MIPFILTER (NONE/POINT/LINEAR),
 *   MIPMAPLODBIAS, texldb bias, and preserves 2x anisotropic minification.
 * - Fast path: single-mip 2D textures with MIN == MAG and non-aniso skip all
 *   derivative/LOD math (covering 100% of dwmcore.dll's Aero Glass samplers).
 */

typedef struct {
    G7_UV_SET uv, dx, dy;
    BOOLEAN valid;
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

static FLOAT umd_snorm8(INT8 x) {
    return (x <= -127) ? -1.0f : (FLOAT)x * (1.0f / 127.0f);
}

static FLOAT umd_snorm16(INT16 x) {
    return (x <= -32767) ? -1.0f : (FLOAT)x * (1.0f / 32767.0f);
}

static FLOAT umd_srgb_to_linear(FLOAT c) {
    c = umd_clamp01(c);
    if (c <= 0.04045f)
        return c * (1.0f / 12.92f);
    return umd_ps_pow((c + 0.055f) / 1.055f, 2.4f);
}

static FLOAT umd_linear_to_srgb(FLOAT c) {
    c = umd_clamp01(c);
    if (c <= 0.0031308f)
        return c * 12.92f;
    return umd_clamp01(1.055f * umd_ps_pow(c, 1.0f / 2.4f) - 0.055f);
}

static void umd_decode_dxt_color(const UINT8 blk[8], UINT lx, UINT ly,
                                 BOOLEAN allow_1bit_alpha, FLOAT out[4]) {
    UINT16 c0 = (UINT16)((UINT)blk[0] | ((UINT)blk[1] << 8u));
    UINT16 c1 = (UINT16)((UINT)blk[2] | ((UINT)blk[3] << 8u));
    UINT32 bits = (UINT32)blk[4] |
                  ((UINT32)blk[5] <<  8u) |
                  ((UINT32)blk[6] << 16u) |
                  ((UINT32)blk[7] << 24u);
    UINT idx = (bits >> (2u * (ly * 4u + lx))) & 3u;

    UINT r0 = (c0 >> 11u) & 31u; r0 = (r0 << 3u) | (r0 >> 2u);
    UINT g0 = (c0 >>  5u) & 63u; g0 = (g0 << 2u) | (g0 >> 4u);
    UINT b0 =  c0         & 31u; b0 = (b0 << 3u) | (b0 >> 2u);

    UINT r1 = (c1 >> 11u) & 31u; r1 = (r1 << 3u) | (r1 >> 2u);
    UINT g1 = (c1 >>  5u) & 63u; g1 = (g1 << 2u) | (g1 >> 4u);
    UINT b1 =  c1         & 31u; b1 = (b1 << 3u) | (b1 >> 2u);

    UINT r, g, b, a = 255u;
    if (!allow_1bit_alpha || c0 > c1) {
        switch (idx) {
        case 0u: r = r0; g = g0; b = b0; break;
        case 1u: r = r1; g = g1; b = b1; break;
        case 2u:
            r = (2u * r0 + r1 + 1u) / 3u;
            g = (2u * g0 + g1 + 1u) / 3u;
            b = (2u * b0 + b1 + 1u) / 3u;
            break;
        default:
            r = (r0 + 2u * r1 + 1u) / 3u;
            g = (g0 + 2u * g1 + 1u) / 3u;
            b = (b0 + 2u * b1 + 1u) / 3u;
            break;
        }
    } else {
        switch (idx) {
        case 0u: r = r0; g = g0; b = b0; break;
        case 1u: r = r1; g = g1; b = b1; break;
        case 2u:
            r = (r0 + r1) / 2u;
            g = (g0 + g1) / 2u;
            b = (b0 + b1) / 2u;
            break;
        default:
            r = 0u; g = 0u; b = 0u; a = 0u;
            break;
        }
    }

    out[0] = (FLOAT)r * (1.0f / 255.0f);
    out[1] = (FLOAT)g * (1.0f / 255.0f);
    out[2] = (FLOAT)b * (1.0f / 255.0f);
    out[3] = (FLOAT)a * (1.0f / 255.0f);
}

static void umd_fetch_texel_rgba(const G7_TEX_MIP *mip, D3DDDIFORMAT fmt,
                                 UINT tx, UINT ty, UINT tz, FLOAT out[4]) {
    if (!mip || !mip->ptr || mip->width == 0u || mip->height == 0u) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        return;
    }
    if (tx >= mip->width)  tx = mip->width - 1u;
    if (ty >= mip->height) ty = mip->height - 1u;
    UINT depth = mip->depth ? mip->depth : 1u;
    if (tz >= depth) tz = depth - 1u;

    const UINT8 *slice = (tz > 0u) ? (mip->ptr + (SIZE_T)tz * (SIZE_T)mip->slice_pitch)
                                   : mip->ptr;

    switch (fmt) {
    case D3DDDIFMT_X8R8G8B8: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 4u;
        out[0] = (FLOAT)p[2] * (1.0f / 255.0f);
        out[1] = (FLOAT)p[1] * (1.0f / 255.0f);
        out[2] = (FLOAT)p[0] * (1.0f / 255.0f);
        out[3] = 1.0f;
        return;
    }
    case D3DDDIFMT_A8R8G8B8: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 4u;
        out[0] = (FLOAT)p[2] * (1.0f / 255.0f);
        out[1] = (FLOAT)p[1] * (1.0f / 255.0f);
        out[2] = (FLOAT)p[0] * (1.0f / 255.0f);
        out[3] = (FLOAT)p[3] * (1.0f / 255.0f);
        return;
    }
    case D3DDDIFMT_R5G6B5: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 2u;
        UINT v = (UINT)p[0] | ((UINT)p[1] << 8u);
        out[0] = (FLOAT)((v >> 11u) & 31u) * (1.0f / 31.0f);
        out[1] = (FLOAT)((v >> 5u) & 63u) * (1.0f / 63.0f);
        out[2] = (FLOAT)(v & 31u) * (1.0f / 31.0f);
        out[3] = 1.0f;
        return;
    }
    case D3DDDIFMT_A1R5G5B5: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 2u;
        UINT v = (UINT)p[0] | ((UINT)p[1] << 8u);
        out[0] = (FLOAT)((v >> 10u) & 31u) * (1.0f / 31.0f);
        out[1] = (FLOAT)((v >> 5u) & 31u) * (1.0f / 31.0f);
        out[2] = (FLOAT)(v & 31u) * (1.0f / 31.0f);
        out[3] = (v & 0x8000u) ? 1.0f : 0.0f;
        return;
    }
    case D3DDDIFMT_A4R4G4B4: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 2u;
        UINT v = (UINT)p[0] | ((UINT)p[1] << 8u);
        out[0] = (FLOAT)((v >> 8u) & 15u) * (1.0f / 15.0f);
        out[1] = (FLOAT)((v >> 4u) & 15u) * (1.0f / 15.0f);
        out[2] = (FLOAT)(v & 15u) * (1.0f / 15.0f);
        out[3] = (FLOAT)((v >> 12u) & 15u) * (1.0f / 15.0f);
        return;
    }
    case D3DDDIFMT_L8: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx;
        FLOAT l = (FLOAT)p[0] * (1.0f / 255.0f);
        out[0] = l;
        out[1] = l;
        out[2] = l;
        out[3] = 1.0f;
        return;
    }
    case D3DDDIFMT_A8: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx;
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 0.0f;
        out[3] = (FLOAT)p[0] * (1.0f / 255.0f);
        return;
    }
    case D3DDDIFMT_V8U8: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 2u;
        out[0] = umd_snorm8((INT8)p[0]);
        out[1] = umd_snorm8((INT8)p[1]);
        out[2] = 1.0f;
        out[3] = 1.0f;
        return;
    }
    case D3DDDIFMT_Q8W8V8U8: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 4u;
        out[0] = umd_snorm8((INT8)p[0]);
        out[1] = umd_snorm8((INT8)p[1]);
        out[2] = umd_snorm8((INT8)p[2]);
        out[3] = umd_snorm8((INT8)p[3]);
        return;
    }
    case D3DDDIFMT_V16U16: {
        const UINT8 *p = slice + (SIZE_T)ty * (SIZE_T)mip->pitch + (SIZE_T)tx * 4u;
        INT16 uv[2];
        umd_copy(uv, p, 4u);
        out[0] = umd_snorm16(uv[0]);
        out[1] = umd_snorm16(uv[1]);
        out[2] = 1.0f;
        out[3] = 1.0f;
        return;
    }
    case D3DDDIFMT_DXT1: {
        const UINT8 *blk = slice + (SIZE_T)(ty >> 2u) * (SIZE_T)mip->pitch +
                           (SIZE_T)(tx >> 2u) * 8u;
        umd_decode_dxt_color(blk, tx & 3u, ty & 3u, TRUE, out);
        return;
    }
    case D3DDDIFMT_DXT2:
    case D3DDDIFMT_DXT3: {
        const UINT8 *blk = slice + (SIZE_T)(ty >> 2u) * (SIZE_T)mip->pitch +
                           (SIZE_T)(tx >> 2u) * 16u;
        umd_decode_dxt_color(blk + 8, tx & 3u, ty & 3u, FALSE, out);
        UINT pidx = (ty & 3u) * 4u + (tx & 3u);
        UINT a4 = ((UINT)blk[pidx >> 1u] >> ((pidx & 1u) * 4u)) & 0x0Fu;
        out[3] = (FLOAT)a4 * (1.0f / 15.0f);
        return;
    }
    case D3DDDIFMT_DXT4:
    case D3DDDIFMT_DXT5: {
        const UINT8 *blk = slice + (SIZE_T)(ty >> 2u) * (SIZE_T)mip->pitch +
                           (SIZE_T)(tx >> 2u) * 16u;
        umd_decode_dxt_color(blk + 8, tx & 3u, ty & 3u, FALSE, out);
        UINT a0 = blk[0];
        UINT a1 = blk[1];
        UINT64 abits = ((UINT64)blk[2]) |
                       ((UINT64)blk[3] <<  8u) |
                       ((UINT64)blk[4] << 16u) |
                       ((UINT64)blk[5] << 24u) |
                       ((UINT64)blk[6] << 32u) |
                       ((UINT64)blk[7] << 40u);
        UINT pidx = (ty & 3u) * 4u + (tx & 3u);
        UINT acode = (UINT)((abits >> (pidx * 3u)) & 7u);
        UINT aval;
        if (acode == 0u) {
            aval = a0;
        } else if (acode == 1u) {
            aval = a1;
        } else if (a0 > a1) {
            aval = ((8u - acode) * a0 + (acode - 1u) * a1 + 3u) / 7u;
        } else if (acode == 6u) {
            aval = 0u;
        } else if (acode == 7u) {
            aval = 255u;
        } else {
            aval = ((6u - acode) * a0 + (acode - 1u) * a1 + 2u) / 5u;
        }
        out[3] = (FLOAT)aval * (1.0f / 255.0f);
        return;
    }
    default:
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        return;
    }
}

static void umd_fetch_texel_opt_srgb(const G7_TEX_MIP *mip, D3DDDIFORMAT fmt,
                                     BOOLEAN do_srgb, UINT tx, UINT ty, UINT tz,
                                     BOOLEAN is_border, UINT32 border, FLOAT out[4]) {
    if (is_border) {
        umd_unpack_argb(border, out);
        return;
    }
    umd_fetch_texel_rgba(mip, fmt, tx, ty, tz, out);
    if (do_srgb) {
        out[0] = umd_srgb_to_linear(out[0]);
        out[1] = umd_srgb_to_linear(out[1]);
        out[2] = umd_srgb_to_linear(out[2]);
    }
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

static void umd_compute_lod_and_min(double rho2, double bias, UINT mip_levels,
                                    BOOLEAN *out_is_min, FLOAT *out_lod) {
    if (!umd_is_finite_d(rho2)) {
        *out_is_min = TRUE;
        *out_lod = (FLOAT)(mip_levels > 0u ? mip_levels - 1u : 0u);
        return;
    }
    if (rho2 <= 0.0) {
        *out_is_min = FALSE;
        *out_lod = -1e6f;
        return;
    }

    BOOLEAN is_min;
    if (bias == 0.0) {
        is_min = (rho2 > 1.0 + 1e-6) ? TRUE : FALSE;
    } else if (bias >= 64.0) {
        is_min = TRUE;
    } else if (bias <= -64.0) {
        is_min = FALSE;
    } else {
        double thresh = umd_ps_exp2_d(-2.0 * bias);
        is_min = (rho2 > thresh * (1.0 + 1e-6)) ? TRUE : FALSE;
    }
    *out_is_min = is_min;

    double lod_d;
    if (rho2 >= 3.4e38) {
        lod_d = 64.0 + bias;
    } else if (rho2 <= 1e-37) {
        lod_d = -64.0 + bias;
    } else {
        lod_d = 0.5 * umd_ps_log2_pos_d((FLOAT)rho2) + bias;
    }
    if (!umd_is_finite_d(lod_d))
        lod_d = 0.0;
    if (lod_d > 64.0) lod_d = 64.0;
    if (lod_d < -64.0) lod_d = -64.0;
    *out_lod = (FLOAT)lod_d;
}

static void umd_select_mips(FLOAT lod, UINT max_mip, UINT mip_count, UINT mip_filter,
                            UINT *out_lvl0, UINT *out_lvl1, FLOAT *out_frac) {
    if (mip_count == 0u)
        mip_count = 1u;
    if (max_mip >= mip_count)
        max_mip = mip_count - 1u;

    if (mip_filter == D3DDDITEXF_NONE || mip_count <= 1u || max_mip >= mip_count - 1u) {
        *out_lvl0 = max_mip;
        *out_lvl1 = max_mip;
        *out_frac = 0.0f;
        return;
    }

    if (!umd_is_finite_f(lod))
        lod = (FLOAT)max_mip;

    if (mip_filter == D3DDDITEXF_POINT) {
        INT lvl = umd_floor_to_int(lod + 0.5f);
        if (lvl < (INT)max_mip)
            lvl = (INT)max_mip;
        if ((UINT)lvl >= mip_count)
            lvl = (INT)(mip_count - 1u);
        *out_lvl0 = (UINT)lvl;
        *out_lvl1 = (UINT)lvl;
        *out_frac = 0.0f;
        return;
    }

    /* D3DDDITEXF_LINEAR (trilinear) */
    if (lod <= (FLOAT)max_mip) {
        *out_lvl0 = max_mip;
        *out_lvl1 = max_mip;
        *out_frac = 0.0f;
        return;
    }
    if (lod >= (FLOAT)(mip_count - 1u)) {
        *out_lvl0 = mip_count - 1u;
        *out_lvl1 = mip_count - 1u;
        *out_frac = 0.0f;
        return;
    }

    INT l0 = umd_floor_to_int(lod);
    if (l0 < (INT)max_mip)
        l0 = (INT)max_mip;
    if ((UINT)l0 >= mip_count - 1u) {
        *out_lvl0 = mip_count - 1u;
        *out_lvl1 = mip_count - 1u;
        *out_frac = 0.0f;
        return;
    }
    *out_lvl0 = (UINT)l0;
    *out_lvl1 = (UINT)l0 + 1u;
    *out_frac = umd_clamp01(lod - (FLOAT)l0);
}

static void umd_sample_2d_point_rgba(const G7_TEX_MIP *mip, D3DDDIFORMAT fmt,
                                     BOOLEAN do_srgb, const UINT *sampler,
                                     BOOLEAN force_clamp, FLOAT u, FLOAT v,
                                     FLOAT out_rgba[4]) {
    UINT addr_u = force_clamp ? D3DTADDRESS_CLAMP : sampler[D3DDDITSS_ADDRESSU];
    UINT addr_v = force_clamp ? D3DTADDRESS_CLAMP : sampler[D3DDDITSS_ADDRESSV];
    UINT32 border = sampler[D3DDDITSS_BORDERCOLOR];
    UINT ix = 0u, iy = 0u;
    BOOLEAN bx = FALSE, by = FALSE;
    if (!umd_tex_axis_point(u, addr_u, mip->width, &ix, &bx) ||
        !umd_tex_axis_point(v, addr_v, mip->height, &iy, &by)) {
        umd_unpack_argb(border, out_rgba);
        return;
    }
    umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, ix, iy, 0u,
                             (bx || by) ? TRUE : FALSE, border, out_rgba);
}

static void umd_sample_2d_bilinear_rgba(const G7_TEX_MIP *mip, D3DDDIFORMAT fmt,
                                        BOOLEAN do_srgb, const UINT *sampler,
                                        BOOLEAN force_clamp, FLOAT u, FLOAT v,
                                        FLOAT out_rgba[4]) {
    UINT addr_u = force_clamp ? D3DTADDRESS_CLAMP : sampler[D3DDDITSS_ADDRESSU];
    UINT addr_v = force_clamp ? D3DTADDRESS_CLAMP : sampler[D3DDDITSS_ADDRESSV];
    UINT32 border = sampler[D3DDDITSS_BORDERCOLOR];

    UINT u0 = 0u, u1 = 0u, v0 = 0u, v1 = 0u;
    BOOLEAN ub0 = FALSE, ub1 = FALSE, vb0 = FALSE, vb1 = FALSE;
    FLOAT fx = 0.0f, fy = 0.0f;
    if (!umd_tex_axis_linear(u, addr_u, mip->width, &u0, &u1, &ub0, &ub1, &fx) ||
        !umd_tex_axis_linear(v, addr_v, mip->height, &v0, &v1, &vb0, &vb1, &fy)) {
        umd_unpack_argb(border, out_rgba);
        return;
    }

    FLOAT c00[4], c10[4], c01[4], c11[4];
    if (!do_srgb && (fmt == D3DDDIFMT_A8R8G8B8 || fmt == D3DDDIFMT_X8R8G8B8)) {
        UINT32 xrgb_or = (fmt == D3DDDIFMT_X8R8G8B8) ? 0xFF000000u : 0u;
        const UINT32 *row0 = (const UINT32 *)(mip->ptr + (SIZE_T)v0 * (SIZE_T)mip->pitch);
        const UINT32 *row1 = (const UINT32 *)(mip->ptr + (SIZE_T)v1 * (SIZE_T)mip->pitch);
        UINT32 p00 = (ub0 || vb0) ? border : (row0[u0] | xrgb_or);
        UINT32 p10 = (ub1 || vb0) ? border : (row0[u1] | xrgb_or);
        UINT32 p01 = (ub0 || vb1) ? border : (row1[u0] | xrgb_or);
        UINT32 p11 = (ub1 || vb1) ? border : (row1[u1] | xrgb_or);
        umd_unpack_argb(p00, c00);
        umd_unpack_argb(p10, c10);
        umd_unpack_argb(p01, c01);
        umd_unpack_argb(p11, c11);
    } else {
        umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, u0, v0, 0u, (ub0 || vb0) ? TRUE : FALSE, border, c00);
        umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, u1, v0, 0u, (ub1 || vb0) ? TRUE : FALSE, border, c10);
        umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, u0, v1, 0u, (ub0 || vb1) ? TRUE : FALSE, border, c01);
        umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, u1, v1, 0u, (ub1 || vb1) ? TRUE : FALSE, border, c11);
    }

    for (UINT ch = 0u; ch < 4u; ch++) {
        FLOAT top = c00[ch] + (c10[ch] - c00[ch]) * fx;
        FLOAT bot = c01[ch] + (c11[ch] - c01[ch]) * fx;
        out_rgba[ch] = top + (bot - top) * fy;
    }
}

/* Sample a single 2D mip level. Preserves 2x anisotropic minification along the
 * principal axis of the pixel footprint when MINFILTER == ANISOTROPIC and
 * MAXANISOTROPY >= 2. */
static void umd_sample_2d_mip_rgba(const G7_TEX_MIP *mip, D3DDDIFORMAT fmt,
                                   BOOLEAN do_srgb, const UINT *sampler,
                                   BOOLEAN force_clamp, BOOLEAN use_linear,
                                   BOOLEAN allow_aniso,
                                   FLOAT u, FLOAT v,
                                   FLOAT ux, FLOAT vx, FLOAT uy, FLOAT vy,
                                   FLOAT out[4]) {
    if (!mip || !mip->ptr || mip->width == 0u || mip->height == 0u) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        return;
    }
    if (!use_linear) {
        umd_sample_2d_point_rgba(mip, fmt, do_srgb, sampler, force_clamp, u, v, out);
        return;
    }
    if (allow_aniso) {
        FLOAT fux = ux * (FLOAT)mip->width,  fuy = uy * (FLOAT)mip->width;
        FLOAT fvx = vx * (FLOAT)mip->height, fvy = vy * (FLOAT)mip->height;
        FLOAT a = fux * fux + fuy * fuy;
        FLOAT b = fux * fvx + fuy * fvy;
        FLOAT c = fvx * fvx + fvy * fvy;
        FLOAT disc = (a - c) * (a - c) + 4.0f * b * b;
        if (disc > 0.0f && umd_is_finite_f(disc)) {
            FLOAT gap = disc * umd_ps_rsq(disc);
            FLOAT major = (a + c + gap) * 0.5f;
            FLOAT minor = (a + c - gap) * 0.5f;
            if (major > 1.0f && major > 2.25f * minor) {
                FLOAT dx = (a >= c) ? (major - c) : b;
                FLOAT dy = (a >= c) ? b : (major - a);
                FLOAT norm = dx * dx + dy * dy;
                if (norm > 0.0f && umd_is_finite_f(norm)) {
                    FLOAT k = 0.25f * major * umd_ps_rsq(major) * umd_ps_rsq(norm);
                    FLOAT du = dx * k / (FLOAT)mip->width;
                    FLOAT dv = dy * k / (FLOAT)mip->height;
                    FLOAT second[4];
                    umd_sample_2d_bilinear_rgba(mip, fmt, do_srgb, sampler, force_clamp,
                                                u - du, v - dv, out);
                    umd_sample_2d_bilinear_rgba(mip, fmt, do_srgb, sampler, force_clamp,
                                                u + du, v + dv, second);
                    for (UINT i = 0u; i < 4u; ++i)
                        out[i] = (out[i] + second[i]) * 0.5f;
                    return;
                }
            }
        }
    }
    umd_sample_2d_bilinear_rgba(mip, fmt, do_srgb, sampler, force_clamp, u, v, out);
}

static void umd_sample_2d_chain_rgba(const G7_TEX_MIP *mips, UINT mip_levels,
                                     D3DDDIFORMAT fmt, BOOLEAN do_srgb,
                                     const UINT *sampler, BOOLEAN force_clamp,
                                     FLOAT u, FLOAT v,
                                     FLOAT du_dx, FLOAT dv_dx, FLOAT du_dy, FLOAT dv_dy,
                                     FLOAT extra_lod_bias, FLOAT out[4]) {
    if (!mips || mip_levels == 0u || !mips[0].ptr || mips[0].width == 0u || mips[0].height == 0u) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        return;
    }

    UINT min_filter = sampler[D3DDDITSS_MINFILTER];
    UINT mag_filter = sampler[D3DDDITSS_MAGFILTER];
    UINT mip_filter = sampler[D3DDDITSS_MIPFILTER];
    UINT max_mip = sampler[D3DDDITSS_MAXMIPLEVEL];
    if (max_mip >= mip_levels)
        max_mip = mip_levels - 1u;

    BOOLEAN min_lin = (min_filter == D3DDDITEXF_LINEAR || min_filter == D3DDDITEXF_ANISOTROPIC)
                          ? TRUE : FALSE;
    BOOLEAN mag_lin = (mag_filter == D3DDDITEXF_LINEAR || mag_filter == D3DDDITEXF_ANISOTROPIC)
                          ? TRUE : FALSE;

    /* Fast path: single active mip, MIN == MAG, non-anisotropic (100% of dwmcore.dll). */
    if ((mip_levels <= 1u || mip_filter == D3DDDITEXF_NONE || max_mip >= mip_levels - 1u) &&
        min_lin == mag_lin && min_filter != D3DDDITEXF_ANISOTROPIC) {
        umd_sample_2d_mip_rgba(&mips[max_mip], fmt, do_srgb, sampler, force_clamp,
                               mag_lin, FALSE, u, v, 0.0f, 0.0f, 0.0f, 0.0f, out);
        return;
    }

    double ux = umd_is_finite_f(du_dx) ? (double)du_dx * (double)mips[0].width  : 0.0;
    double vx = umd_is_finite_f(dv_dx) ? (double)dv_dx * (double)mips[0].height : 0.0;
    double uy = umd_is_finite_f(du_dy) ? (double)du_dy * (double)mips[0].width  : 0.0;
    double vy = umd_is_finite_f(dv_dy) ? (double)dv_dy * (double)mips[0].height : 0.0;
    double rx2 = ux * ux + vx * vx;
    double ry2 = uy * uy + vy * vy;
    double rho2 = (rx2 > ry2) ? rx2 : ry2;

    FLOAT sampler_bias = umd_ps_u2f(sampler[D3DDDITSS_MIPMAPLODBIAS]);
    double bias = 0.0;
    if (umd_is_finite_f(sampler_bias))
        bias += (double)sampler_bias;
    if (umd_is_finite_f(extra_lod_bias))
        bias += (double)extra_lod_bias;

    BOOLEAN is_min = FALSE;
    FLOAT lod = 0.0f;
    umd_compute_lod_and_min(rho2, bias, mip_levels, &is_min, &lod);

    BOOLEAN use_linear = is_min ? min_lin : mag_lin;
    BOOLEAN allow_aniso = (use_linear && !force_clamp &&
                           min_filter == D3DDDITEXF_ANISOTROPIC &&
                           sampler[D3DDDITSS_MAXANISOTROPY] >= 2u) ? TRUE : FALSE;

    UINT lvl0 = max_mip, lvl1 = max_mip;
    FLOAT frac = 0.0f;
    umd_select_mips(lod, max_mip, mip_levels, mip_filter, &lvl0, &lvl1, &frac);

    umd_sample_2d_mip_rgba(&mips[lvl0], fmt, do_srgb, sampler, force_clamp,
                           use_linear, allow_aniso, u, v, du_dx, dv_dx, du_dy, dv_dy, out);
    if (lvl1 != lvl0 && frac > 0.0f) {
        FLOAT c1[4];
        umd_sample_2d_mip_rgba(&mips[lvl1], fmt, do_srgb, sampler, force_clamp,
                               use_linear, allow_aniso, u, v, du_dx, dv_dx, du_dy, dv_dy, c1);
        for (UINT ch = 0u; ch < 4u; ++ch)
            out[ch] += (c1[ch] - out[ch]) * frac;
    }
}

static void umd_sample_cube_rgba(const G7_TEX_VIEW *view, const UINT *sampler,
                                 BOOLEAN do_srgb, const G7_SM2_TEX_REQ *req, FLOAT out[4]) {
    FLOAT x = req->u, y = req->v, z = req->w;
    UINT face = 0u;
    FLOAT uf = 0.5f, vf = 0.5f;
    FLOAT duf_dx = 0.0f, dvf_dx = 0.0f, duf_dy = 0.0f, dvf_dy = 0.0f;

    if (umd_is_finite_f(x) && umd_is_finite_f(y) && umd_is_finite_f(z)) {
        FLOAT ax = umd_ps_abs(x);
        FLOAT ay = umd_ps_abs(y);
        FLOAT az = umd_ps_abs(z);
        FLOAT sc = 0.0f, tc = 0.0f, ma = 0.0f;
        FLOAT dsc_dx = 0.0f, dtc_dx = 0.0f, dma_dx = 0.0f;
        FLOAT dsc_dy = 0.0f, dtc_dy = 0.0f, dma_dy = 0.0f;

        if (ax >= ay && ax >= az) {
            if (x >= 0.0f) {
                face = 0u; /* +X */
                sc = -z; tc = -y; ma = x;
                dsc_dx = -req->dw_dx; dtc_dx = -req->dv_dx; dma_dx = req->du_dx;
                dsc_dy = -req->dw_dy; dtc_dy = -req->dv_dy; dma_dy = req->du_dy;
            } else {
                face = 1u; /* -X */
                sc = z; tc = -y; ma = -x;
                dsc_dx = req->dw_dx; dtc_dx = -req->dv_dx; dma_dx = -req->du_dx;
                dsc_dy = req->dw_dy; dtc_dy = -req->dv_dy; dma_dy = -req->du_dy;
            }
        } else if (ay >= ax && ay >= az) {
            if (y >= 0.0f) {
                face = 2u; /* +Y */
                sc = x; tc = z; ma = y;
                dsc_dx = req->du_dx; dtc_dx = req->dw_dx; dma_dx = req->dv_dx;
                dsc_dy = req->du_dy; dtc_dy = req->dw_dy; dma_dy = req->dv_dy;
            } else {
                face = 3u; /* -Y */
                sc = x; tc = -z; ma = -y;
                dsc_dx = req->du_dx; dtc_dx = -req->dw_dx; dma_dx = -req->dv_dx;
                dsc_dy = req->du_dy; dtc_dy = -req->dw_dy; dma_dy = -req->dv_dy;
            }
        } else {
            if (z >= 0.0f) {
                face = 4u; /* +Z */
                sc = x; tc = -y; ma = z;
                dsc_dx = req->du_dx; dtc_dx = -req->dv_dx; dma_dx = req->dw_dx;
                dsc_dy = req->du_dy; dtc_dy = -req->dv_dy; dma_dy = req->dw_dy;
            } else {
                face = 5u; /* -Z */
                sc = -x; tc = -y; ma = -z;
                dsc_dx = -req->du_dx; dtc_dx = -req->dv_dx; dma_dx = -req->dw_dx;
                dsc_dy = -req->du_dy; dtc_dy = -req->dv_dy; dma_dy = -req->dw_dy;
            }
        }

        if (ma > 1e-30f) {
            double inv_ma = 1.0 / (double)ma;
            uf = umd_clamp01((FLOAT)(0.5 * ((double)sc * inv_ma + 1.0)));
            vf = umd_clamp01((FLOAT)(0.5 * ((double)tc * inv_ma + 1.0)));
            double inv_2ma2 = 0.5 * inv_ma * inv_ma;
            if (umd_is_finite_f(dsc_dx) && umd_is_finite_f(dma_dx)) {
                FLOAT d = (FLOAT)(((double)dsc_dx * (double)ma - (double)sc * (double)dma_dx) * inv_2ma2);
                duf_dx = umd_is_finite_f(d) ? d : 0.0f;
            }
            if (umd_is_finite_f(dtc_dx) && umd_is_finite_f(dma_dx)) {
                FLOAT d = (FLOAT)(((double)dtc_dx * (double)ma - (double)tc * (double)dma_dx) * inv_2ma2);
                dvf_dx = umd_is_finite_f(d) ? d : 0.0f;
            }
            if (umd_is_finite_f(dsc_dy) && umd_is_finite_f(dma_dy)) {
                FLOAT d = (FLOAT)(((double)dsc_dy * (double)ma - (double)sc * (double)dma_dy) * inv_2ma2);
                duf_dy = umd_is_finite_f(d) ? d : 0.0f;
            }
            if (umd_is_finite_f(dtc_dy) && umd_is_finite_f(dma_dy)) {
                FLOAT d = (FLOAT)(((double)dtc_dy * (double)ma - (double)tc * (double)dma_dy) * inv_2ma2);
                dvf_dy = umd_is_finite_f(d) ? d : 0.0f;
            }
        }
    }

    UINT face_base = face * view->mip_levels;
    umd_sample_2d_chain_rgba(&view->subs[face_base], view->mip_levels, view->format, do_srgb,
                             sampler, TRUE, uf, vf, duf_dx, dvf_dx, duf_dy, dvf_dy,
                             req->lod_bias, out);
}

static void umd_sample_volume_mip_rgba(const G7_TEX_MIP *mip, D3DDDIFORMAT fmt,
                                       BOOLEAN do_srgb, const UINT *sampler,
                                       BOOLEAN use_linear, FLOAT u, FLOAT v, FLOAT w,
                                       FLOAT out[4]) {
    if (!mip || !mip->ptr || mip->width == 0u || mip->height == 0u) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        return;
    }
    UINT depth = mip->depth ? mip->depth : 1u;
    UINT addr_u = sampler[D3DDDITSS_ADDRESSU];
    UINT addr_v = sampler[D3DDDITSS_ADDRESSV];
    UINT addr_w = sampler[D3DDDITSS_ADDRESSW];
    UINT32 border = sampler[D3DDDITSS_BORDERCOLOR];

    if (!use_linear) {
        UINT ix = 0u, iy = 0u, iz = 0u;
        BOOLEAN bx = FALSE, by = FALSE, bz = FALSE;
        if (!umd_tex_axis_point(u, addr_u, mip->width, &ix, &bx) ||
            !umd_tex_axis_point(v, addr_v, mip->height, &iy, &by) ||
            !umd_tex_axis_point(w, addr_w, depth, &iz, &bz)) {
            umd_unpack_argb(border, out);
            return;
        }
        umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, ix, iy, iz,
                                 (bx || by || bz) ? TRUE : FALSE, border, out);
        return;
    }

    UINT us[2] = { 0u, 0u }, vs[2] = { 0u, 0u }, ws[2] = { 0u, 0u };
    BOOLEAN ub[2] = { FALSE, FALSE }, vb[2] = { FALSE, FALSE }, wb[2] = { FALSE, FALSE };
    FLOAT fx = 0.0f, fy = 0.0f, fz = 0.0f;
    if (!umd_tex_axis_linear(u, addr_u, mip->width,  &us[0], &us[1], &ub[0], &ub[1], &fx) ||
        !umd_tex_axis_linear(v, addr_v, mip->height, &vs[0], &vs[1], &vb[0], &vb[1], &fy) ||
        !umd_tex_axis_linear(w, addr_w, depth,       &ws[0], &ws[1], &wb[0], &wb[1], &fz)) {
        umd_unpack_argb(border, out);
        return;
    }

    FLOAT wx[2] = { 1.0f - fx, fx };
    FLOAT wy[2] = { 1.0f - fy, fy };
    FLOAT wz[2] = { 1.0f - fz, fz };
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 0.0f;
    for (UINT k = 0u; k < 2u; ++k) {
        for (UINT j = 0u; j < 2u; ++j) {
            FLOAT wjk = wy[j] * wz[k];
            for (UINT i = 0u; i < 2u; ++i) {
                FLOAT tap[4];
                umd_fetch_texel_opt_srgb(mip, fmt, do_srgb, us[i], vs[j], ws[k],
                                         (ub[i] || vb[j] || wb[k]) ? TRUE : FALSE, border, tap);
                FLOAT wt = wx[i] * wjk;
                out[0] += tap[0] * wt;
                out[1] += tap[1] * wt;
                out[2] += tap[2] * wt;
                out[3] += tap[3] * wt;
            }
        }
    }
}

static void umd_sample_volume_chain_rgba(const G7_TEX_MIP *mips, UINT mip_levels,
                                         D3DDDIFORMAT fmt, BOOLEAN do_srgb,
                                         const UINT *sampler, const G7_SM2_TEX_REQ *req,
                                         FLOAT out[4]) {
    if (!mips || mip_levels == 0u || !mips[0].ptr || mips[0].width == 0u || mips[0].height == 0u) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        return;
    }

    UINT min_filter = sampler[D3DDDITSS_MINFILTER];
    UINT mag_filter = sampler[D3DDDITSS_MAGFILTER];
    UINT mip_filter = sampler[D3DDDITSS_MIPFILTER];
    UINT max_mip = sampler[D3DDDITSS_MAXMIPLEVEL];
    if (max_mip >= mip_levels)
        max_mip = mip_levels - 1u;

    BOOLEAN min_lin = (min_filter == D3DDDITEXF_LINEAR || min_filter == D3DDDITEXF_ANISOTROPIC)
                          ? TRUE : FALSE;
    BOOLEAN mag_lin = (mag_filter == D3DDDITEXF_LINEAR || mag_filter == D3DDDITEXF_ANISOTROPIC)
                          ? TRUE : FALSE;

    if ((mip_levels <= 1u || mip_filter == D3DDDITEXF_NONE || max_mip >= mip_levels - 1u) &&
        min_lin == mag_lin) {
        umd_sample_volume_mip_rgba(&mips[max_mip], fmt, do_srgb, sampler, mag_lin,
                                   req->u, req->v, req->w, out);
        return;
    }

    UINT d0 = mips[0].depth ? mips[0].depth : 1u;
    double ux = umd_is_finite_f(req->du_dx) ? (double)req->du_dx * (double)mips[0].width  : 0.0;
    double vx = umd_is_finite_f(req->dv_dx) ? (double)req->dv_dx * (double)mips[0].height : 0.0;
    double wx = umd_is_finite_f(req->dw_dx) ? (double)req->dw_dx * (double)d0             : 0.0;
    double uy = umd_is_finite_f(req->du_dy) ? (double)req->du_dy * (double)mips[0].width  : 0.0;
    double vy = umd_is_finite_f(req->dv_dy) ? (double)req->dv_dy * (double)mips[0].height : 0.0;
    double wy = umd_is_finite_f(req->dw_dy) ? (double)req->dw_dy * (double)d0             : 0.0;
    double rx2 = ux * ux + vx * vx + wx * wx;
    double ry2 = uy * uy + vy * vy + wy * wy;
    double rho2 = (rx2 > ry2) ? rx2 : ry2;

    FLOAT sampler_bias = umd_ps_u2f(sampler[D3DDDITSS_MIPMAPLODBIAS]);
    double bias = 0.0;
    if (umd_is_finite_f(sampler_bias))
        bias += (double)sampler_bias;
    if (umd_is_finite_f(req->lod_bias))
        bias += (double)req->lod_bias;

    BOOLEAN is_min = FALSE;
    FLOAT lod = 0.0f;
    umd_compute_lod_and_min(rho2, bias, mip_levels, &is_min, &lod);

    BOOLEAN use_linear = is_min ? min_lin : mag_lin;
    UINT lvl0 = max_mip, lvl1 = max_mip;
    FLOAT frac = 0.0f;
    umd_select_mips(lod, max_mip, mip_levels, mip_filter, &lvl0, &lvl1, &frac);

    umd_sample_volume_mip_rgba(&mips[lvl0], fmt, do_srgb, sampler, use_linear,
                               req->u, req->v, req->w, out);
    if (lvl1 != lvl0 && frac > 0.0f) {
        FLOAT c1[4];
        umd_sample_volume_mip_rgba(&mips[lvl1], fmt, do_srgb, sampler, use_linear,
                                   req->u, req->v, req->w, c1);
        for (UINT ch = 0u; ch < 4u; ++ch)
            out[ch] += (c1[ch] - out[ch]) * frac;
    }
}

static void umd_sample_view_rgba(const G7_TEX_VIEW *view, const G7_PIPELINE_STATE *st,
                                 const G7_SM2_TEX_REQ *req, FLOAT out_rgba[4]) {
    const UINT *sampler = st->tss[view->stage];
    BOOLEAN do_srgb = (sampler[D3DDDITSS_SRGBTEXTURE] != 0u && view->is_srgb_fmt) ? TRUE : FALSE;

    if (req->sampler_type == G7_SM2_SAMPLER_CUBE && view->is_cubemap &&
        view->surf_count >= 6u * view->mip_levels) {
        umd_sample_cube_rgba(view, sampler, do_srgb, req, out_rgba);
        return;
    }
    if (req->sampler_type == G7_SM2_SAMPLER_VOLUME && view->is_volume) {
        umd_sample_volume_chain_rgba(view->subs, view->mip_levels, view->format, do_srgb,
                                     sampler, req, out_rgba);
        return;
    }
    umd_sample_2d_chain_rgba(view->subs, view->mip_levels, view->format, do_srgb,
                             sampler, FALSE, req->u, req->v,
                             req->du_dx, req->dv_dx, req->du_dy, req->dv_dy,
                             req->lod_bias, out_rgba);
}

static UINT32 umd_sample_tex_filtered(const G7_TEX_VIEW *view, const G7_PIPELINE_STATE *st,
                                      const G7_SM2_TEX_REQ *req) {
    if (!view->subs || !view->subs[0].ptr || view->subs[0].width == 0u || view->subs[0].height == 0u)
        return 0xFFFFFFFFu;
    FLOAT rgba[4];
    umd_sample_view_rgba(view, st, req, rgba);
    return umd_pack_color(rgba[0], rgba[1], rgba[2], rgba[3]);
}
#endif

static void umd_tss_arg(UINT arg, UINT32 diffuse, UINT32 current, UINT32 texel, UINT32 tfactor, UINT32 constant,
#ifdef G7_LAB_PS20
                        UINT32 specular,
#endif
                        UINT32 *r, UINT32 *g, UINT32 *b, UINT32 *a) {
    UINT32 src = diffuse;
    switch (arg & D3DTA_SELECTMASK) {
    case D3DTA_TEXTURE:  src = texel; break;
    case D3DTA_TFACTOR:  src = tfactor; break;
    case D3DTA_CONSTANT: src = constant; break;
    case D3DTA_CURRENT:  src = current; break;
#ifdef G7_LAB_PS20
    case D3DTA_SPECULAR: src = specular; break;
#endif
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
static void umd_blend_factor_f(UINT factor,
                               FLOAT sr, FLOAT sg, FLOAT sb, FLOAT sa,
                               FLOAT dr, FLOAT dg, FLOAT db, FLOAT da,
                               UINT32 bfac,
                               FLOAT *fr, FLOAT *fg, FLOAT *fb, FLOAT *fa) {
    switch (factor) {
    case D3DBLEND_ZERO:         *fr = 0.0f;      *fg = 0.0f;      *fb = 0.0f;      *fa = 0.0f;      break;
    case D3DBLEND_ONE:          *fr = 1.0f;      *fg = 1.0f;      *fb = 1.0f;      *fa = 1.0f;      break;
    case D3DBLEND_SRCCOLOR:     *fr = sr;        *fg = sg;        *fb = sb;        *fa = sa;        break;
    case D3DBLEND_INVSRCCOLOR:  *fr = 1.0f - sr; *fg = 1.0f - sg; *fb = 1.0f - sb; *fa = 1.0f - sa; break;
    case D3DBLEND_SRCALPHA:     *fr = sa;        *fg = sa;        *fb = sa;        *fa = sa;        break;
    case D3DBLEND_INVSRCALPHA:  *fr = 1.0f - sa; *fg = 1.0f - sa; *fb = 1.0f - sa; *fa = 1.0f - sa; break;
    case D3DBLEND_DESTALPHA:    *fr = da;        *fg = da;        *fb = da;        *fa = da;        break;
    case D3DBLEND_INVDESTALPHA: *fr = 1.0f - da; *fg = 1.0f - da; *fb = 1.0f - da; *fa = 1.0f - da; break;
    case D3DBLEND_DESTCOLOR:    *fr = dr;        *fg = dg;        *fb = db;        *fa = da;        break;
    case D3DBLEND_INVDESTCOLOR: *fr = 1.0f - dr; *fg = 1.0f - dg; *fb = 1.0f - db; *fa = 1.0f - da; break;
    case D3DBLEND_SRCALPHASAT: {
        FLOAT inv_da = 1.0f - da;
        FLOAT f = (sa < inv_da) ? sa : inv_da;
        *fr = f; *fg = f; *fb = f; *fa = 1.0f;
        break;
    }
    case D3DBLEND_BLENDFACTOR:
        *fr = (FLOAT)((bfac >> 16u) & 0xFFu) * (1.0f / 255.0f);
        *fg = (FLOAT)((bfac >>  8u) & 0xFFu) * (1.0f / 255.0f);
        *fb = (FLOAT)( bfac         & 0xFFu) * (1.0f / 255.0f);
        *fa = (FLOAT)((bfac >> 24u) & 0xFFu) * (1.0f / 255.0f);
        break;
    case D3DBLEND_INVBLENDFACTOR:
        *fr = 1.0f - (FLOAT)((bfac >> 16u) & 0xFFu) * (1.0f / 255.0f);
        *fg = 1.0f - (FLOAT)((bfac >>  8u) & 0xFFu) * (1.0f / 255.0f);
        *fb = 1.0f - (FLOAT)( bfac         & 0xFFu) * (1.0f / 255.0f);
        *fa = 1.0f - (FLOAT)((bfac >> 24u) & 0xFFu) * (1.0f / 255.0f);
        break;
    default:
        *fr = 1.0f; *fg = 1.0f; *fb = 1.0f; *fa = 1.0f;
        break;
    }
}

static FLOAT umd_blend_op_f(UINT op, FLOAT s, FLOAT sf, FLOAT d, FLOAT df) {
    FLOAT a = s * sf;
    FLOAT b = d * df;
    switch (op) {
    case D3DBLENDOP_SUBTRACT:    return umd_clamp01(a - b);
    case D3DBLENDOP_REVSUBTRACT: return umd_clamp01(b - a);
    case D3DBLENDOP_MIN:         return s < d ? s : d;
    case D3DBLENDOP_MAX:         return s > d ? s : d;
    case D3DBLENDOP_ADD:
    default:                     return umd_clamp01(a + b);
    }
}

typedef struct {
    const G7_RASTER_CTX *rc;
    const G7_PIPELINE_STATE *state;
} G7_SAMPLER;

static inline __attribute__((always_inline)) UINT32
umd_div255(UINT32 x) {
    x += 128u;
    return (x + (x >> 8u)) >> 8u;
}

static inline __attribute__((always_inline)) UINT32
umd_div255_2x8(UINT32 rb) {
    rb += 0x00800080u;
    return ((rb + ((rb >> 8u) & 0x00FF00FFu)) >> 8u) & 0x00FF00FFu;
}

static inline __attribute__((always_inline)) UINT32
umd_add_sat_2x8(UINT32 a, UINT32 b) {
    UINT32 sum = a + b;
    UINT32 ov = sum & 0x01000100u;
    return (sum | (ov - (ov >> 8u))) & 0x00FF00FFu;
}

static inline __attribute__((always_inline)) UINT32
umd_lerp_argb(UINT32 p0, UINT32 p1, UINT32 ix) {
    UINT32 omx = 256u - ix;
    UINT32 rb = (((p0 & 0x00FF00FFu) * omx + (p1 & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    UINT32 ag = ((((p0 >> 8u) & 0x00FF00FFu) * omx + ((p1 >> 8u) & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    return rb | (ag << 8u);
}

static inline __attribute__((always_inline)) UINT32
umd_bilinear_argb(UINT32 p00, UINT32 p10, UINT32 p01, UINT32 p11,
                  UINT32 ix, UINT32 iy) {
    UINT32 omx = 256u - ix;
    UINT32 omy = 256u - iy;
    UINT32 top_rb = (((p00 & 0x00FF00FFu) * omx + (p10 & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    UINT32 bot_rb = (((p01 & 0x00FF00FFu) * omx + (p11 & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    UINT32 res_rb = ((top_rb * omy + bot_rb * iy + 0x00800080u) >> 8u) & 0x00FF00FFu;
    UINT32 top_ag = ((((p00 >> 8u) & 0x00FF00FFu) * omx + ((p10 >> 8u) & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    UINT32 bot_ag = ((((p01 >> 8u) & 0x00FF00FFu) * omx + ((p11 >> 8u) & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    UINT32 res_ag = ((top_ag * omy + bot_ag * iy + 0x00800080u) >> 8u) & 0x00FF00FFu;
    return res_rb | (res_ag << 8u);
}

static inline __attribute__((always_inline)) UINT32
umd_sample_2d_fast_argb(const G7_TEX_VIEW *view, UINT32 border,
                        FLOAT u, FLOAT v) {
    const G7_TEX_MIP *mip = &view->sub0;
    const UINT8 *ptr = mip->ptr;
    UINT w = mip->width;
    UINT h = mip->height;
    UINT pitch = mip->pitch;

    /* Fast interior path: u, v in [0, 1] proves finite and skips wrap/clamp. */
    if (!(u >= 0.0f && u <= 1.0f)) {
        if (!umd_is_finite_f(u))
            return border;
        if (view->fast_addr_u == 0u) {
            u = (u < 0.0f) ? 0.0f : 1.0f;
        } else if (u >= 16777216.0f || u <= -16777216.0f) {
            u = 0.0f;
        } else {
            INT fl = (INT)u;
            if ((FLOAT)fl > u) fl--;
            u -= (FLOAT)fl;
            if (u < 0.0f || u >= 1.0f) u = 0.0f;
        }
    } else if (u == 1.0f && view->fast_addr_u != 0u) {
        u = 0.0f;
    }

    if (!(v >= 0.0f && v <= 1.0f)) {
        if (!umd_is_finite_f(v))
            return border;
        if (view->fast_addr_v == 0u) {
            v = (v < 0.0f) ? 0.0f : 1.0f;
        } else if (v >= 16777216.0f || v <= -16777216.0f) {
            v = 0.0f;
        } else {
            INT fl = (INT)v;
            if ((FLOAT)fl > v) fl--;
            v -= (FLOAT)fl;
            if (v < 0.0f || v >= 1.0f) v = 0.0f;
        }
    } else if (v == 1.0f && view->fast_addr_v != 0u) {
        v = 0.0f;
    }

    UINT32 px;
    if (view->fast_mode == 1u) {
        INT tx = (INT)(u * (FLOAT)w);
        INT ty = (INT)(v * (FLOAT)h);
        if (tx >= (INT)w) tx = (INT)w - 1;
        if (ty >= (INT)h) ty = (INT)h - 1;
        px = ((const UINT32 *)(ptr + (SIZE_T)ty * (SIZE_T)pitch))[tx];
    } else {
        FLOAT fx = u * (FLOAT)w - 0.5f;
        FLOAT fy = v * (FLOAT)h - 0.5f;
        INT x0, x1, y0, y1;
        FLOAT wx, wy;
        if (fx >= 0.0f && fx < (FLOAT)(w - 1u)) {
            x0 = (INT)fx;
            x1 = x0 + 1;
            wx = fx - (FLOAT)x0;
        } else {
            x0 = (INT)fx;
            if ((FLOAT)x0 > fx) x0--;
            wx = fx - (FLOAT)x0;
            if (wx < 0.0f) wx = 0.0f;
            else if (wx > 1.0f) wx = 1.0f;
            if (view->fast_addr_u == 0u) {
                x1 = x0 + 1;
                if (x0 < 0) x0 = 0;
                else if (x0 >= (INT)w) x0 = (INT)w - 1;
                if (x1 < 0) x1 = 0;
                else if (x1 >= (INT)w) x1 = (INT)w - 1;
            } else {
                if (x0 < 0) x0 = (INT)w - 1;
                else if (x0 >= (INT)w) x0 = 0;
                x1 = (x0 + 1 < (INT)w) ? (x0 + 1) : 0;
            }
        }
        if (fy >= 0.0f && fy < (FLOAT)(h - 1u)) {
            y0 = (INT)fy;
            y1 = y0 + 1;
            wy = fy - (FLOAT)y0;
        } else {
            y0 = (INT)fy;
            if ((FLOAT)y0 > fy) y0--;
            wy = fy - (FLOAT)y0;
            if (wy < 0.0f) wy = 0.0f;
            else if (wy > 1.0f) wy = 1.0f;
            if (view->fast_addr_v == 0u) {
                y1 = y0 + 1;
                if (y0 < 0) y0 = 0;
                else if (y0 >= (INT)h) y0 = (INT)h - 1;
                if (y1 < 0) y1 = 0;
                else if (y1 >= (INT)h) y1 = (INT)h - 1;
            } else {
                if (y0 < 0) y0 = (INT)h - 1;
                else if (y0 >= (INT)h) y0 = 0;
                y1 = (y0 + 1 < (INT)h) ? (y0 + 1) : 0;
            }
        }

        const UINT32 *row0 = (const UINT32 *)(ptr + (SIZE_T)y0 * (SIZE_T)pitch);
        const UINT32 *row1 = (const UINT32 *)(ptr + (SIZE_T)y1 * (SIZE_T)pitch);
        UINT32 ix = (UINT32)(wx * 256.0f + 0.5f);
        UINT32 iy = (UINT32)(wy * 256.0f + 0.5f);
        px = umd_bilinear_argb(row0[x0], row0[x1], row1[x0], row1[x1], ix, iy);
    }

    if (view->fast_xrgb)
        px |= 0xFF000000u;
    return px;
}

static inline __attribute__((always_inline)) void
umd_sample_2d_fast_rgba(const G7_TEX_VIEW *view, UINT32 border,
                        FLOAT u, FLOAT v, FLOAT out[4]) {
    const FLOAT inv255 = 1.0f / 255.0f;
    UINT32 px = umd_sample_2d_fast_argb(view, border, u, v);
    out[0] = (FLOAT)((px >> 16u) & 255u) * inv255;
    out[1] = (FLOAT)((px >>  8u) & 255u) * inv255;
    out[2] = (FLOAT)( px         & 255u) * inv255;
    out[3] = (FLOAT)( px >> 24u)         * inv255;
}

static void umd_ps_sample(void *ctx, const G7_SM2_TEX_REQ *req, FLOAT out_rgba[4]) {
    const G7_SAMPLER *sampler = (const G7_SAMPLER *)ctx;
    if (!sampler || !req || req->sampler >= G7_TEXTURE_INPUTS) {
        out_rgba[0] = 0.0f;
        out_rgba[1] = 0.0f;
        out_rgba[2] = 0.0f;
        out_rgba[3] = 1.0f;
        return;
    }
    const G7_TEX_VIEW *view = &sampler->rc->tex[req->sampler];
    if (view->fast_mode != 0u && view->subs && req->sampler_type == G7_SM2_SAMPLER_2D) {
        umd_sample_2d_fast_rgba(view, sampler->state->tss[view->stage][D3DDDITSS_BORDERCOLOR],
                                req->u, req->v, out_rgba);
        return;
    }
    if (!view->subs || !view->subs[0].ptr) {
        /* D3D9 pixel shader unbound sampler returns opaque black (0, 0, 0, 1). */
        out_rgba[0] = 0.0f;
        out_rgba[1] = 0.0f;
        out_rgba[2] = 0.0f;
        out_rgba[3] = 1.0f;
        return;
    }
    umd_sample_view_rgba(view, sampler->state, req, out_rgba);
}

static __attribute__((noinline)) void
umd_ps_sample_2d_slow(const G7_SAMPLER *sampler, UINT sampler_idx,
                      FLOAT u, FLOAT v, FLOAT out_rgba[4]) {
    if (!sampler || sampler_idx >= G7_TEXTURE_INPUTS) {
        out_rgba[0] = 0.0f;
        out_rgba[1] = 0.0f;
        out_rgba[2] = 0.0f;
        out_rgba[3] = 1.0f;
        return;
    }
    const G7_TEX_VIEW *view = &sampler->rc->tex[sampler_idx];
    if (!view->subs || !view->subs[0].ptr) {
        out_rgba[0] = 0.0f;
        out_rgba[1] = 0.0f;
        out_rgba[2] = 0.0f;
        out_rgba[3] = 1.0f;
        return;
    }
    G7_SM2_TEX_REQ req;
    req.sampler = sampler_idx;
    req.sampler_type = (UINT8)G7_SM2_SAMPLER_2D;
    req.u = u;
    req.v = v;
    req.w = 0.0f;
    req.du_dx = 0.0f;
    req.dv_dx = 0.0f;
    req.dw_dx = 0.0f;
    req.du_dy = 0.0f;
    req.dv_dy = 0.0f;
    req.dw_dy = 0.0f;
    req.lod_bias = 0.0f;
    umd_sample_view_rgba(view, sampler->state, &req, out_rgba);
}

static void umd_ps_sample_2d_fast(void *ctx, UINT sampler_idx, FLOAT u, FLOAT v, FLOAT out_rgba[4]) {
    const G7_SAMPLER *sampler = (const G7_SAMPLER *)ctx;
    if (sampler && sampler_idx < G7_TEXTURE_INPUTS) {
        const G7_TEX_VIEW *view = &sampler->rc->tex[sampler_idx];
        if (view->fast_mode != 0u && view->subs) {
            umd_sample_2d_fast_rgba(view, sampler->state->tss[view->stage][D3DDDITSS_BORDERCOLOR],
                                    u, v, out_rgba);
            return;
        }
    }
    umd_ps_sample_2d_slow(sampler, sampler_idx, u, v, out_rgba);
}

static inline __attribute__((always_inline)) void
umd_write_pixel_fast_blend_argb(const G7_RASTER_CTX *rc, UINT32 *dst_px, UINT32 src) {
    UINT8 fb = rc->fast_blend;
    if (fb == 0u) {
        *dst_px = rc->rt_is_xrgb ? (src | 0xFF000000u) : src;
        return;
    }
    UINT32 sa = src >> 24u;
    if (fb == 1u) {
        /* Premultiplied alpha: SRC=ONE, DST=INVSRCALPHA, OP=ADD */
        if (sa == 255u) {
            *dst_px = src;
            return;
        }
        if (src == 0u) {
            if (rc->rt_is_xrgb)
                *dst_px |= 0xFF000000u;
            return;
        }
        UINT32 inv_sa = 255u - sa;
        UINT32 dst = *dst_px;
        UINT32 d_rb = umd_div255_2x8((dst & 0x00FF00FFu) * inv_sa);
        UINT32 d_ag = umd_div255_2x8(((dst >> 8u) & 0x00FF00FFu) * inv_sa);
        UINT32 out_rb = umd_add_sat_2x8(src & 0x00FF00FFu, d_rb);
        UINT32 out_ag = umd_add_sat_2x8((src >> 8u) & 0x00FF00FFu, d_ag);
        UINT32 out = out_rb | (out_ag << 8u);
        if (rc->rt_is_xrgb)
            out |= 0xFF000000u;
        *dst_px = out;
        return;
    }
    /* fb == 2u: Straight alpha: SRC=SRCALPHA, DST=INVSRCALPHA, OP=ADD */
    if (sa == 255u) {
        *dst_px = src;
        return;
    }
    if (sa == 0u) {
        if (rc->rt_is_xrgb)
            *dst_px |= 0xFF000000u;
        return;
    }
    UINT32 inv_sa = 255u - sa;
    UINT32 dst = *dst_px;
    UINT32 s_rb = umd_div255_2x8((src & 0x00FF00FFu) * sa);
    UINT32 s_ag = umd_div255_2x8(((src >> 8u) & 0x00FF00FFu) * sa);
    UINT32 d_rb = umd_div255_2x8((dst & 0x00FF00FFu) * inv_sa);
    UINT32 d_ag = umd_div255_2x8(((dst >> 8u) & 0x00FF00FFu) * inv_sa);
    UINT32 out_rb = umd_add_sat_2x8(s_rb, d_rb);
    UINT32 out_ag = umd_add_sat_2x8(s_ag, d_ag);
    UINT32 out = out_rb | (out_ag << 8u);
    if (rc->rt_is_xrgb)
        out |= 0xFF000000u;
    *dst_px = out;
}

static inline __attribute__((always_inline)) void
umd_write_pixel_fast_blend(const G7_RASTER_CTX *rc, UINT32 *dst_px,
                           UINT32 sr, UINT32 sg, UINT32 sb, UINT32 sa) {
    umd_write_pixel_fast_blend_argb(rc, dst_px,
                                    (sa << 24u) | (sr << 16u) | (sg << 8u) | sb);
}

static void umd_write_pixel_slow(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                 UINT32 *dst_px,
                                 FLOAT fr, FLOAT fg, FLOAT fb, FLOAT fa, BOOLEAN has_float_src,
                                 UINT32 sr, UINT32 sg, UINT32 sb, UINT32 sa, FLOAT fog) {
    UINT32 mask = st->rs[D3DDDIRS_COLORWRITEENABLE] & 0x0Fu;
    if (mask == 0u)
        return;

    UINT32 dst = *dst_px;
    UINT32 out_r = sr, out_g = sg, out_b = sb, out_a = sa;
    if (st->rs[D3DDDIRS_SRGBWRITEENABLE]) {
        if (!has_float_src) {
            fr = (FLOAT)sr * (1.0f / 255.0f);
            fg = (FLOAT)sg * (1.0f / 255.0f);
            fb = (FLOAT)sb * (1.0f / 255.0f);
            fa = (FLOAT)sa * (1.0f / 255.0f);
        }
        if (st->rs[D3DDDIRS_FOGENABLE]) {
            UINT32 fc = st->rs[D3DDDIRS_FOGCOLOR];
            FLOAT ff = umd_clamp01(fog);
            FLOAT inv_f = 1.0f - ff;
            fr = ff * fr + inv_f * ((FLOAT)((fc >> 16u) & 255u) * (1.0f / 255.0f));
            fg = ff * fg + inv_f * ((FLOAT)((fc >>  8u) & 255u) * (1.0f / 255.0f));
            fb = ff * fb + inv_f * ((FLOAT)( fc         & 255u) * (1.0f / 255.0f));
        }
        FLOAT br = fr, bg = fg, bb = fb, ba = fa;
        if (st->rs[D3DDDIRS_ALPHABLENDENABLE]) {
            FLOAT dr = umd_srgb_to_linear((FLOAT)((dst >> 16u) & 0xFFu) * (1.0f / 255.0f));
            FLOAT dg = umd_srgb_to_linear((FLOAT)((dst >>  8u) & 0xFFu) * (1.0f / 255.0f));
            FLOAT db = umd_srgb_to_linear((FLOAT)( dst         & 0xFFu) * (1.0f / 255.0f));
            FLOAT da = rc->rt_is_xrgb ? 1.0f : ((FLOAT)((dst >> 24u) & 0xFFu) * (1.0f / 255.0f));
            UINT32 bfac = st->rs[D3DDDIRS_BLENDFACTOR];
            FLOAT sfr, sfg, sfb, sfa, dfr, dfg, dfb, dfa;
            umd_blend_factor_f(st->rs[D3DDDIRS_SRCBLEND], fr, fg, fb, fa, dr, dg, db, da, bfac,
                               &sfr, &sfg, &sfb, &sfa);
            umd_blend_factor_f(st->rs[D3DDDIRS_DESTBLEND], fr, fg, fb, fa, dr, dg, db, da, bfac,
                               &dfr, &dfg, &dfb, &dfa);
            UINT op = st->rs[D3DDDIRS_BLENDOP];
            br = umd_blend_op_f(op, fr, sfr, dr, dfr);
            bg = umd_blend_op_f(op, fg, sfg, dg, dfg);
            bb = umd_blend_op_f(op, fb, sfb, db, dfb);
            if (st->rs[D3DDDIRS_SEPARATEALPHABLENDENABLE]) {
                FLOAT asfr, asfg, asfb, asfa, adfr, adfg, adfb, adfa;
                umd_blend_factor_f(st->rs[D3DDDIRS_SRCBLENDALPHA], fr, fg, fb, fa, dr, dg, db, da, bfac,
                                   &asfr, &asfg, &asfb, &asfa);
                umd_blend_factor_f(st->rs[D3DDDIRS_DESTBLENDALPHA], fr, fg, fb, fa, dr, dg, db, da, bfac,
                                   &adfr, &adfg, &adfb, &adfa);
                ba = umd_blend_op_f(st->rs[D3DDDIRS_BLENDOPALPHA], fa, asfa, da, adfa);
            } else {
                ba = umd_blend_op_f(op, fa, sfa, da, dfa);
            }
        }
        out_r = umd_f_to_u8(umd_linear_to_srgb(br));
        out_g = umd_f_to_u8(umd_linear_to_srgb(bg));
        out_b = umd_f_to_u8(umd_linear_to_srgb(bb));
        out_a = umd_f_to_u8(ba);
    } else {
        if (st->rs[D3DDDIRS_FOGENABLE]) {
            /* Separate interpolated vertex fog affects RGB, never source alpha. */
            UINT32 fc = st->rs[D3DDDIRS_FOGCOLOR];
            UINT f = umd_f_to_u8(fog);
            sr = (f * sr + (255u - f) * ((fc >> 16u) & 255u) + 127u) / 255u;
            sg = (f * sg + (255u - f) * ((fc >>  8u) & 255u) + 127u) / 255u;
            sb = (f * sb + (255u - f) * ( fc         & 255u) + 127u) / 255u;
            out_r = sr; out_g = sg; out_b = sb;
        }
        if (st->rs[D3DDDIRS_ALPHABLENDENABLE]) {
            UINT32 dr = (dst >> 16u) & 0xFFu;
            UINT32 dg = (dst >>  8u) & 0xFFu;
            UINT32 db =  dst         & 0xFFu;
            UINT32 da = rc->rt_is_xrgb ? 255u : ((dst >> 24u) & 0xFFu);
            UINT32 sfr, sfg, sfb, sfa, dfr, dfg, dfb, dfa;
            UINT32 bfac = st->rs[D3DDDIRS_BLENDFACTOR];
            umd_blend_factor(st->rs[D3DDDIRS_SRCBLEND], sr, sg, sb, sa, dr, dg, db, da, bfac,
                             &sfr, &sfg, &sfb, &sfa);
            umd_blend_factor(st->rs[D3DDDIRS_DESTBLEND], sr, sg, sb, sa, dr, dg, db, da, bfac,
                             &dfr, &dfg, &dfb, &dfa);
            UINT op = st->rs[D3DDDIRS_BLENDOP];
            out_r = umd_blend_op(op, sr, sfr, dr, dfr);
            out_g = umd_blend_op(op, sg, sfg, dg, dfg);
            out_b = umd_blend_op(op, sb, sfb, db, dfb);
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
        }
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

static inline void umd_shade_pixel_fast(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                        UINT32 *dst_row, LONG x,
                                        const FLOAT color[4], const FLOAT color1[4],
                                        const FLOAT tc[UMD_SM2_TEX_COMPONENTS]) {
    FLOAT out[4];
    FLOAT ps_depth = 0.0f;
    BOOLEAN ps_depth_written = FALSE;
    BOOLEAN discard = FALSE;
    G7_SAMPLER sampler = { rc, st };
    if (!umd_sm2_exec_ps_fast(&st->ps->program, rc->ps_eff_consts,
                              color, color1, tc,
                              &sampler, umd_ps_sample, umd_ps_sample_2d_fast, out,
                              &ps_depth, &ps_depth_written, &discard) || discard)
        return;

    UINT32 sr = umd_f_to_u8(out[0]);
    UINT32 sg = umd_f_to_u8(out[1]);
    UINT32 sb = umd_f_to_u8(out[2]);
    UINT32 sa = umd_f_to_u8(out[3]);

    if (rc->fast_write && rc->fast_blend < 3u) {
        umd_write_pixel_fast_blend(rc, &dst_row[x], sr, sg, sb, sa);
        return;
    }

    if (st->rs[D3DDDIRS_ALPHATESTENABLE]) {
        if (!umd_alpha_test(st->rs[D3DDDIRS_ALPHAFUNC], sa, st->rs[D3DDDIRS_ALPHAREF] & 0xFFu))
            return;
    }
    umd_write_pixel_slow(rc, st, &dst_row[x],
                         umd_clamp01(out[0]), umd_clamp01(out[1]),
                         umd_clamp01(out[2]), umd_clamp01(out[3]), TRUE,
                         sr, sg, sb, sa, 1.0f);
}

static void umd_write_pixel_full(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                 LONG x, LONG y, UINT32 diffuse, UINT32 specular, FLOAT fog,
                                 FLOAT z, BOOLEAN is_ccw, const G7_TEX_DERIV *td) {
#else
static void umd_write_pixel(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                            LONG x, LONG y, UINT32 diffuse, FLOAT u, FLOAT v, FLOAT fog) {
#endif
    if (x < rc->clip.left || x >= rc->clip.right || y < rc->clip.top || y >= rc->clip.bottom)
        return;

    UINT32 sr, sg, sb, sa;
#ifdef G7_LAB_PS20
    FLOAT fr = 0.0f, fg = 0.0f, fb = 0.0f, fa = 0.0f;
    BOOLEAN has_float_src = FALSE;

    if (st->ps) {
        FLOAT color[4] = {
            ((diffuse >> 16u) & 255u) * (1.0f / 255.0f),
            ((diffuse >>  8u) & 255u) * (1.0f / 255.0f),
            ( diffuse         & 255u) * (1.0f / 255.0f),
            ((diffuse >> 24u) & 255u) * (1.0f / 255.0f)
        };
        FLOAT color1[4] = {
            ((specular >> 16u) & 255u) * (1.0f / 255.0f),
            ((specular >>  8u) & 255u) * (1.0f / 255.0f),
            ( specular         & 255u) * (1.0f / 255.0f),
            ((specular >> 24u) & 255u) * (1.0f / 255.0f)
        };
        static const FLOAT default_tc[UMD_SM2_TEX_COMPONENTS] = {
            0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f,
            0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f,
            0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f,
            0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f
        };
        const FLOAT *tc = td ? td->uv.c : default_tc;
        BOOLEAN deriv = (td && td->valid && rc->ps_need_derivs) ? TRUE : FALSE;
        FLOAT out[4];
        FLOAT ps_depth = 0.0f;
        BOOLEAN ps_depth_written = FALSE;
        BOOLEAN discard = FALSE;
        G7_SAMPLER sampler = { rc, st };
        BOOLEAN ps_ok;
        if (!deriv && rc->has_ps_eff_consts) {
            ps_ok = umd_sm2_exec_ps_fast(&st->ps->program, rc->ps_eff_consts,
                                         color, color1, tc,
                                         &sampler, umd_ps_sample, umd_ps_sample_2d_fast, out,
                                         &ps_depth, &ps_depth_written, &discard);
        } else {
            ps_ok = umd_sm2_exec_ps(&st->ps->program, st->ps_constants,
                                    color, color1, tc,
                                    deriv ? td->dx.c : NULL,
                                    deriv ? td->dy.c : NULL,
                                    &sampler, umd_ps_sample, out,
                                    &ps_depth, &ps_depth_written, &discard);
        }
        if (!ps_ok || discard)
            return;
        if (ps_depth_written)
            z = ps_depth;
        fr = umd_clamp01(out[0]);
        fg = umd_clamp01(out[1]);
        fb = umd_clamp01(out[2]);
        fa = umd_clamp01(out[3]);
        has_float_src = TRUE;
        sr = umd_f_to_u8(fr);
        sg = umd_f_to_u8(fg);
        sb = umd_f_to_u8(fb);
        sa = umd_f_to_u8(fa);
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
            UINT coord = stage[D3DDDITSS_TEXCOORDINDEX];
            if (coord >= G7_TEXTURE_INPUTS) return;
            G7_SM2_TEX_REQ req;
            req.sampler = i;
            req.sampler_type = view->is_cubemap ? (UINT8)G7_SM2_SAMPLER_CUBE :
                               view->is_volume  ? (UINT8)G7_SM2_SAMPLER_VOLUME :
                                                  (UINT8)G7_SM2_SAMPLER_2D;
            if (td) {
                UINT j = 4u * coord;
                req.u = td->uv.c[j + 0u];
                req.v = td->uv.c[j + 1u];
                req.w = td->uv.c[j + 2u];
                if (td->valid && rc->ff_need_derivs) {
                    req.du_dx = td->dx.c[j + 0u];
                    req.dv_dx = td->dx.c[j + 1u];
                    req.dw_dx = td->dx.c[j + 2u];
                    req.du_dy = td->dy.c[j + 0u];
                    req.dv_dy = td->dy.c[j + 1u];
                    req.dw_dy = td->dy.c[j + 2u];
                } else {
                    req.du_dx = 0.0f; req.dv_dx = 0.0f; req.dw_dx = 0.0f;
                    req.du_dy = 0.0f; req.dv_dy = 0.0f; req.dw_dy = 0.0f;
                }
            } else {
                req.u = 0.0f; req.v = 0.0f; req.w = 0.0f;
                req.du_dx = 0.0f; req.dv_dx = 0.0f; req.dw_dx = 0.0f;
                req.du_dy = 0.0f; req.dv_dy = 0.0f; req.dw_dy = 0.0f;
            }
            req.lod_bias = 0.0f;
            UINT32 texel = umd_sample_tex_filtered(view, st, &req);
#else
            UINT32 texel = umd_sample_tex(view, st, u, v);
#endif
            UINT32 tfactor = st->rs[D3DDDIRS_TEXTUREFACTOR];
            UINT32 tconst = stage[D3DDDITSS_CONSTANT];
            UINT32 c1r, c1g, c1b, c1a, c2r, c2g, c2b, c2a;
#ifdef G7_LAB_PS20
            umd_tss_arg(stage[D3DDDITSS_COLORARG1], diffuse, current, texel, tfactor, tconst,
                        specular, &c1r, &c1g, &c1b, &c1a);
            umd_tss_arg(stage[D3DDDITSS_COLORARG2], diffuse, current, texel, tfactor, tconst,
                        specular, &c2r, &c2g, &c2b, &c2a);
#else
            umd_tss_arg(stage[D3DDDITSS_COLORARG1], diffuse, current, texel, tfactor, tconst,
                        &c1r, &c1g, &c1b, &c1a);
            umd_tss_arg(stage[D3DDDITSS_COLORARG2], diffuse, current, texel, tfactor, tconst,
                        &c2r, &c2g, &c2b, &c2a);
#endif
            sr = umd_tss_combine_ch(color_op, c1r, c2r);
            sg = umd_tss_combine_ch(color_op, c1g, c2g);
            sb = umd_tss_combine_ch(color_op, c1b, c2b);

            if (alpha_op == D3DTOP_DISABLE) {
                sa = (current >> 24u) & 0xFFu;
            } else {
                UINT32 a1r, a1g, a1b, a1a, a2r, a2g, a2b, a2a;
#ifdef G7_LAB_PS20
                umd_tss_arg(stage[D3DDDITSS_ALPHAARG1], diffuse, current, texel, tfactor, tconst,
                            specular, &a1r, &a1g, &a1b, &a1a);
                umd_tss_arg(stage[D3DDDITSS_ALPHAARG2], diffuse, current, texel, tfactor, tconst,
                            specular, &a2r, &a2g, &a2b, &a2a);
#else
                umd_tss_arg(stage[D3DDDITSS_ALPHAARG1], diffuse, current, texel, tfactor, tconst,
                            &a1r, &a1g, &a1b, &a1a);
                umd_tss_arg(stage[D3DDDITSS_ALPHAARG2], diffuse, current, texel, tfactor, tconst,
                            &a2r, &a2g, &a2b, &a2a);
#endif
                sa = umd_tss_combine_ch(alpha_op, a1a, a2a);
            }
            current = (sa << 24) | (sr << 16) | (sg << 8) | sb;
        }
#ifdef G7_LAB_PS20
        if (st->rs[D3DDDIRS_SPECULARENABLE]) {
            UINT32 spec_r = (specular >> 16u) & 0xFFu;
            UINT32 spec_g = (specular >>  8u) & 0xFFu;
            UINT32 spec_b =  specular         & 0xFFu;
            sr = (sr + spec_r > 255u) ? 255u : (sr + spec_r);
            sg = (sg + spec_g > 255u) ? 255u : (sg + spec_g);
            sb = (sb + spec_b > 255u) ? 255u : (sb + spec_b);
        }
#endif
    }

#ifdef G7_LAB_PS20
    if (rc->fast_write && rc->fast_blend < 3u) {
        UINT32 *dst_px = (UINT32 *)(rc->rt_ptr + (SIZE_T)y * (SIZE_T)rc->rt_pitch) + x;
        umd_write_pixel_fast_blend(rc, dst_px, sr, sg, sb, sa);
        return;
    }

    if (st->rs[D3DDDIRS_ALPHATESTENABLE]) {
        if (!umd_alpha_test(st->rs[D3DDDIRS_ALPHAFUNC], sa, st->rs[D3DDDIRS_ALPHAREF] & 0xFFu))
            return;
    }

    if (rc->use_z || rc->use_stencil) {
        if (!umd_depth_stencil_test_and_write(rc->ds_ptr, rc->ds_pitch,
                                              rc->ds_width, rc->ds_height,
                                              rc->ds_format,
                                              rc->use_z, rc->use_stencil,
                                              st, x, y, z, is_ccw))
            return;
    }

    UINT32 *dst_px = (UINT32 *)(rc->rt_ptr + (SIZE_T)y * (SIZE_T)rc->rt_pitch) + x;
    umd_write_pixel_slow(rc, st, dst_px, fr, fg, fb, fa, has_float_src, sr, sg, sb, sa, fog);
#else
    if (st->rs[D3DDDIRS_ALPHATESTENABLE]) {
        if (!umd_alpha_test(st->rs[D3DDDIRS_ALPHAFUNC], sa, st->rs[D3DDDIRS_ALPHAREF] & 0xFFu))
            return;
    }

    UINT32 mask = st->rs[D3DDDIRS_COLORWRITEENABLE] & 0x0Fu;
    if (mask == 0u)
        return;

    UINT32 *dst_px = (UINT32 *)(rc->rt_ptr + (SIZE_T)y * (SIZE_T)rc->rt_pitch) + x;
    UINT32 dst = *dst_px;

    UINT32 out_r = sr, out_g = sg, out_b = sb, out_a = sa;
    {
        if (st->rs[D3DDDIRS_FOGENABLE]) {
            /* Separate interpolated vertex fog affects RGB, never source alpha. */
            UINT32 fc = st->rs[D3DDDIRS_FOGCOLOR];
            UINT f = umd_f_to_u8(fog);
            sr = (f * sr + (255u - f) * ((fc >> 16) & 255u) + 127u) / 255u;
            sg = (f * sg + (255u - f) * ((fc >> 8) & 255u) + 127u) / 255u;
            sb = (f * sb + (255u - f) * (fc & 255u) + 127u) / 255u;
            out_r = sr; out_g = sg; out_b = sb;
        }

        if (st->rs[D3DDDIRS_ALPHABLENDENABLE]) {
            UINT32 dr = (dst >> 16u) & 0xFFu;
            UINT32 dg = (dst >> 8u) & 0xFFu;
            UINT32 db = dst & 0xFFu;
            UINT32 da = rc->rt_is_xrgb ? 255u : ((dst >> 24u) & 0xFFu);
            UINT32 sfr, sfg, sfb, sfa, dfr, dfg, dfb, dfa;
            umd_blend_factor(st->rs[D3DDDIRS_SRCBLEND], sr, sg, sb, sa, dr, dg, db, da,
                             &sfr, &sfg, &sfb, &sfa);
            umd_blend_factor(st->rs[D3DDDIRS_DESTBLEND], sr, sg, sb, sa, dr, dg, db, da,
                             &dfr, &dfg, &dfb, &dfa);
            UINT op = st->rs[D3DDDIRS_BLENDOP];
            out_r = umd_blend_op(op, sr, sfr, dr, dfr);
            out_g = umd_blend_op(op, sg, sfg, dg, dfg);
            out_b = umd_blend_op(op, sb, sfb, db, dfb);
            out_a = umd_blend_op(op, sa, sfa, da, dfa);
        }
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
#endif
}

#ifdef G7_LAB_PS20
static void umd_write_pixel_ex(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                               LONG x, LONG y, UINT32 diffuse, FLOAT fog,
                               FLOAT z, BOOLEAN is_ccw, const G7_TEX_DERIV *td) {
    umd_write_pixel_full(rc, st, x, y, diffuse, 0xFF000000u, fog, z, is_ccw, td);
}
#endif

static void umd_raster_point(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                             const G7_SW_VERT *v) {
    LONG x = (LONG)umd_floor_to_int(v->x + 0.5f);
    LONG y = (LONG)umd_floor_to_int(v->y + 0.5f);
#ifdef G7_LAB_PS20
    G7_TEX_DERIV td = { .valid = TRUE, .uv = v->uv };
    umd_write_pixel_full(rc, st, x, y, umd_pack_color(v->r, v->g, v->b, v->a),
                         umd_pack_color(v->sr, v->sg, v->sb, v->sa),
                         v->fog, v->z, FALSE, &td);
#else
    umd_write_pixel(rc, st, x, y, umd_pack_color(v->r, v->g, v->b, v->a), v->uv.c[0], v->uv.c[1], v->fog);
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
    UINT32 flat_spec = umd_pack_color(a->sr, a->sg, a->sb, a->sa);
    G7_TEX_DERIV td = { .valid = TRUE };
    for (UINT j = 0u; j < G7_UV_COMPONENTS; ++j)
        td.dx.c[j] = (b->uv.c[j] - a->uv.c[j]) * inv;
#endif

    for (INT i = 0; i <= end; i++) {
        FLOAT t = (FLOAT)i * inv;
        LONG x = (LONG)umd_floor_to_int(a->x + dx * t + 0.5f);
        LONG y = (LONG)umd_floor_to_int(a->y + dy * t + 0.5f);
        UINT32 col = flat ? flat_col : umd_pack_color(a->r + (b->r - a->r) * t,
                                                      a->g + (b->g - a->g) * t,
                                                      a->b + (b->b - a->b) * t,
                                                      a->a + (b->a - a->a) * t);
#ifdef G7_LAB_PS20
        UINT32 spec = flat ? flat_spec : umd_pack_color(a->sr + (b->sr - a->sr) * t,
                                                        a->sg + (b->sg - a->sg) * t,
                                                        a->sb + (b->sb - a->sb) * t,
                                                        a->sa + (b->sa - a->sa) * t);
        for (UINT j = 0u; j < G7_UV_COMPONENTS; ++j)
            td.uv.c[j] = a->uv.c[j] + (b->uv.c[j] - a->uv.c[j]) * t;
        FLOAT z = a->z + (b->z - a->z) * t;
        umd_write_pixel_full(rc, st, x, y, col, spec, a->fog + (b->fog - a->fog) * t, z, FALSE, &td);
#else
        FLOAT u = a->uv.c[0] + (b->uv.c[0] - a->uv.c[0]) * t;
        FLOAT v = a->uv.c[1] + (b->uv.c[1] - a->uv.c[1]) * t;
        umd_write_pixel(rc, st, x, y, col, u, v, a->fog + (b->fog - a->fog) * t);
#endif
    }
}

static BOOLEAN umd_edge_is_top_left(double ax, double ay, double bx, double by) {
    return (by < ay) || (by == ay && bx > ax);
}

#ifdef G7_LAB_PS20
static inline BOOLEAN umd_edge_in(double e, BOOLEAN tl) {
    return (e > 0.0 || (e == 0.0 && tl)) ? TRUE : FALSE;
}

static inline INT64 umd_d_to_i64_round(double x) {
    return (x >= 0.0) ? (INT64)(x + 0.5) : (INT64)(x - 0.5);
}

static inline INT64 umd_d_to_i64_floor(double x) {
    INT64 i = (INT64)x;
    return ((double)i > x) ? (i - 1) : i;
}

static inline void umd_span_copy_u32(UINT32 *dst, const UINT32 *src, UINT count,
                                     BOOLEAN force_opaque) {
    if (dst + count <= src || src + count <= dst) {
        UINT32 * restrict d = dst;
        const UINT32 * restrict s = src;
        if (!force_opaque) {
            for (UINT i = 0u; i < count; ++i)
                d[i] = s[i];
        } else {
            for (UINT i = 0u; i < count; ++i)
                d[i] = s[i] | 0xFF000000u;
        }
    } else if (!force_opaque) {
        for (UINT i = 0u; i < count; ++i)
            dst[i] = src[i];
    } else {
        for (UINT i = 0u; i < count; ++i)
            dst[i] = src[i] | 0xFF000000u;
    }
}

static inline void umd_span_fill_u32(UINT32 *dst, UINT32 val, UINT count) {
    for (UINT i = 0u; i < count; ++i)
        dst[i] = val;
}

static inline __attribute__((always_inline)) UINT32
umd_mul_argb_const(UINT32 px, BOOLEAN scalar_mul,
                   UINT32 mr, UINT32 mg, UINT32 mb, UINT32 ma) {
    if (scalar_mul) {
        UINT32 rb = (((px & 0x00FF00FFu) * mr + 0x00800080u) >> 8u) & 0x00FF00FFu;
        UINT32 ag = ((((px >> 8u) & 0x00FF00FFu) * mr + 0x00800080u) >> 8u) & 0x00FF00FFu;
        return rb | (ag << 8u);
    }
    UINT32 r = (((px >> 16u) & 0xFFu) * mr + 128u) >> 8u;
    UINT32 g = (((px >>  8u) & 0xFFu) * mg + 128u) >> 8u;
    UINT32 b = (( px         & 0xFFu) * mb + 128u) >> 8u;
    UINT32 a = (((px >> 24u) & 0xFFu) * ma + 128u) >> 8u;
    return (a << 24u) | (r << 16u) | (g << 8u) | b;
}

static inline void umd_span_write_solid(const G7_RASTER_CTX *rc, UINT32 *dst,
                                        UINT count, UINT32 src) {
    UINT8 fb = rc->fast_blend;
    if (fb == 0u) {
        umd_span_fill_u32(dst, rc->rt_is_xrgb ? (src | 0xFF000000u) : src, count);
        return;
    }
    UINT32 sa = src >> 24u;
    if (sa == 255u) {
        umd_span_fill_u32(dst, src, count);
        return;
    }
    if ((fb == 1u && src == 0u) || (fb == 2u && sa == 0u)) {
        if (rc->rt_is_xrgb) {
            for (UINT i = 0u; i < count; ++i)
                dst[i] |= 0xFF000000u;
        }
        return;
    }
    UINT32 inv_sa = 255u - sa;
    UINT32 s_rb = src & 0x00FF00FFu;
    UINT32 s_ag = (src >> 8u) & 0x00FF00FFu;
    if (fb == 2u) {
        s_rb = umd_div255_2x8(s_rb * sa);
        s_ag = umd_div255_2x8(s_ag * sa);
    }
    UINT32 xrgb_mask = rc->rt_is_xrgb ? 0xFF000000u : 0u;
    for (UINT i = 0u; i < count; ++i) {
        UINT32 d = dst[i];
        UINT32 d_rb = umd_div255_2x8((d & 0x00FF00FFu) * inv_sa);
        UINT32 d_ag = umd_div255_2x8(((d >> 8u) & 0x00FF00FFu) * inv_sa);
        UINT32 out_rb = umd_add_sat_2x8(s_rb, d_rb);
        UINT32 out_ag = umd_add_sat_2x8(s_ag, d_ag);
        dst[i] = out_rb | (out_ag << 8u) | xrgb_mask;
    }
}

static inline void umd_span_tex_1to1(const G7_RASTER_CTX *rc, UINT32 *dst,
                                     const UINT32 *src, UINT count,
                                     BOOLEAN fast_xrgb, INT force_a,
                                     BOOLEAN do_mul, BOOLEAN scalar_mul,
                                     UINT32 mr, UINT32 mg, UINT32 mb, UINT32 ma) {
    if (fast_xrgb && force_a < 0)
        force_a = 255;
    if (!do_mul) {
        if (rc->fast_blend == 0u || force_a == 255) {
            if (rc->rt_is_xrgb || force_a == 255) {
                umd_span_copy_u32(dst, src, count, TRUE);
            } else if (force_a < 0) {
                umd_span_copy_u32(dst, src, count, FALSE);
            } else {
                UINT32 am = (UINT32)force_a << 24u;
                for (UINT i = 0u; i < count; ++i)
                    dst[i] = (src[i] & 0x00FFFFFFu) | am;
            }
            return;
        }
        if (force_a < 0) {
            for (UINT i = 0u; i < count; ++i)
                umd_write_pixel_fast_blend_argb(rc, &dst[i], src[i]);
        } else {
            UINT32 am = (UINT32)force_a << 24u;
            for (UINT i = 0u; i < count; ++i)
                umd_write_pixel_fast_blend_argb(rc, &dst[i], (src[i] & 0x00FFFFFFu) | am);
        }
        return;
    }
    UINT32 xrgb_or = fast_xrgb ? 0xFF000000u : 0u;
    for (UINT i = 0u; i < count; ++i) {
        UINT32 px = umd_mul_argb_const(src[i] | xrgb_or, scalar_mul, mr, mg, mb, ma);
        umd_write_pixel_fast_blend_argb(rc, &dst[i], px);
    }
}

static inline void umd_span_tex_affine(const G7_RASTER_CTX *rc,
                                       const G7_TEX_VIEW *view,
                                       UINT32 *dst, UINT count,
                                       double u_xl, double v_xl,
                                       double du_dx, double dv_dx,
                                       INT force_a, BOOLEAN do_mul, BOOLEAN scalar_mul,
                                       UINT32 mr, UINT32 mg, UINT32 mb, UINT32 ma,
                                       UINT32 border) {
    if (view->fast_xrgb && force_a < 0)
        force_a = 255;
    const G7_TEX_MIP *mip = &view->sub0;
    const UINT8 *tptr = mip->ptr;
    UINT tw = mip->width;
    UINT th = mip->height;
    UINT tpitch = mip->pitch;
    double dsu_dx = du_dx * (double)tw;
    double dsv_dx = dv_dx * (double)th;
    double u_end = u_xl + (double)(count - 1u) * du_dx;
    double v_end = v_xl + (double)(count - 1u) * dv_dx;

    /* 1:1 horizontal span fast path (covers both POINT and center-aligned LINEAR). */
    if (view->fast_mode == 1u) {
        if (u_xl >= 0.0 && u_xl < 1.0 && u_end >= 0.0 && u_end < 1.0 &&
            v_xl >= 0.0 && v_xl < 1.0 && v_end >= 0.0 && v_end < 1.0) {
            double su0 = u_xl * (double)tw;
            double sv0 = v_xl * (double)th;
            double su_end = su0 + (double)(count - 1u) * dsu_dx;
            double sv_end = sv0 + (double)(count - 1u) * dsv_dx;
            LONG sx0 = (LONG)su0;
            LONG sy0 = (LONG)sv0;
            BOOLEAN x_1to1 = ((su0 >= (double)sx0 + 1e-4 && su0 < (double)(sx0 + 1) - 1e-4 &&
                               su_end >= (double)(sx0 + (LONG)count - 1) + 1e-4 &&
                               su_end < (double)(sx0 + (LONG)count) - 1e-4) ||
                              (su0 == (double)sx0 && dsu_dx == 1.0)) ? TRUE : FALSE;
            BOOLEAN y_1to1 = ((sv0 >= (double)sy0 + 1e-4 && sv0 < (double)(sy0 + 1) - 1e-4 &&
                               sv_end >= (double)sy0 + 1e-4 && sv_end < (double)(sy0 + 1) - 1e-4) ||
                              (sv0 == (double)sy0 && dsv_dx == 0.0)) ? TRUE : FALSE;
            if (x_1to1 && y_1to1 &&
                sx0 >= 0 && sx0 + (LONG)count <= (LONG)tw &&
                sy0 >= 0 && sy0 < (LONG)th) {
                const UINT32 *src = (const UINT32 *)(tptr + (SIZE_T)sy0 * (SIZE_T)tpitch) + sx0;
                umd_span_tex_1to1(rc, dst, src, count, view->fast_xrgb, force_a,
                                  do_mul, scalar_mul, mr, mg, mb, ma);
                return;
            }
        }
    } else {
        if (u_xl >= 0.0 && u_xl <= 1.0 && u_end >= 0.0 && u_end <= 1.0 &&
            v_xl >= 0.0 && v_xl <= 1.0 && v_end >= 0.0 && v_end <= 1.0) {
            double su0 = u_xl * (double)tw - 0.5;
            double sv0 = v_xl * (double)th - 0.5;
            LONG sx0 = (LONG)(su0 + 0.5);
            LONG sy0 = (LONG)(sv0 + 0.5);
            double su_end = su0 + (double)(count - 1u) * dsu_dx;
            double sv_end = sv0 + (double)(count - 1u) * dsv_dx;
            double ex0 = su0 - (double)sx0; if (ex0 < 0.0) ex0 = -ex0;
            double ex1 = su_end - (double)(sx0 + (LONG)count - 1); if (ex1 < 0.0) ex1 = -ex1;
            double ey0 = sv0 - (double)sy0; if (ey0 < 0.0) ey0 = -ey0;
            double ey1 = sv_end - (double)sy0; if (ey1 < 0.0) ey1 = -ey1;
            if (ex0 < 1e-3 && ex1 < 1e-3 && ey0 < 1e-3 && ey1 < 1e-3 &&
                sx0 >= 0 && sx0 + (LONG)count <= (LONG)tw &&
                sy0 >= 0 && sy0 < (LONG)th) {
                const UINT32 *src = (const UINT32 *)(tptr + (SIZE_T)sy0 * (SIZE_T)tpitch) + sx0;
                umd_span_tex_1to1(rc, dst, src, count, view->fast_xrgb, force_a,
                                  do_mul, scalar_mul, mr, mg, mb, ma);
                return;
            }
        }
    }

    double su_chk0 = u_xl * (double)tw;
    double su_chk1 = u_end * (double)tw;
    double sv_chk0 = v_xl * (double)th;
    double sv_chk1 = v_end * (double)th;
    if (!umd_is_finite_d(su_chk0) || !umd_is_finite_d(su_chk1) ||
        !umd_is_finite_d(sv_chk0) || !umd_is_finite_d(sv_chk1) ||
        !(su_chk0 > -1e6 && su_chk0 < 1e6 && su_chk1 > -1e6 && su_chk1 < 1e6 &&
          sv_chk0 > -1e6 && sv_chk0 < 1e6 && sv_chk1 > -1e6 && sv_chk1 < 1e6)) {
        FLOAT uf = (FLOAT)u_xl, vf = (FLOAT)v_xl;
        FLOAT duf = (FLOAT)du_dx, dvf = (FLOAT)dv_dx;
        for (UINT i = 0u; i < count; ++i) {
            UINT32 px = umd_sample_2d_fast_argb(view, border, uf, vf);
            if (do_mul)
                px = umd_mul_argb_const(px, scalar_mul, mr, mg, mb, ma);
            else if (force_a >= 0)
                px = (px & 0x00FFFFFFu) | ((UINT32)force_a << 24u);
            umd_write_pixel_fast_blend_argb(rc, &dst[i], px);
            uf += duf;
            vf += dvf;
        }
        return;
    }

    UINT8 addr_u = view->fast_addr_u;
    UINT8 addr_v = view->fast_addr_v;
    BOOLEAN fast_xrgb = view->fast_xrgb;
    UINT32 xrgb_or = fast_xrgb ? 0xFF000000u : 0u;
    UINT32 force_a_bits = (force_a >= 0) ? ((UINT32)force_a << 24u) : 0u;

    if (view->fast_mode == 1u) {
        /* General affine POINT in 32.32 fixed-point. */
        INT64 u_fp = umd_d_to_i64_floor(su_chk0 * 4294967296.0);
        INT64 v_fp = umd_d_to_i64_floor(sv_chk0 * 4294967296.0);
        INT64 du_fp = umd_d_to_i64_round(dsu_dx * 4294967296.0);
        INT64 dv_fp = umd_d_to_i64_round(dsv_dx * 4294967296.0);

        if (dv_fp == 0) {
            INT ty = (INT)(v_fp >> 32);
            if ((UINT)ty >= th) {
                if (addr_v == 0u)
                    ty = (ty < 0) ? 0 : (INT)th - 1;
                else {
                    ty %= (INT)th;
                    if (ty < 0) ty += (INT)th;
                }
            }
            const UINT32 *src_row = (const UINT32 *)(tptr + (SIZE_T)ty * (SIZE_T)tpitch);
            for (UINT i = 0u; i < count; ++i) {
                INT tx = (INT)(u_fp >> 32);
                if ((UINT)tx >= tw) {
                    if (addr_u == 0u)
                        tx = (tx < 0) ? 0 : (INT)tw - 1;
                    else {
                        tx %= (INT)tw;
                        if (tx < 0) tx += (INT)tw;
                    }
                }
                UINT32 px = src_row[tx];
                if (do_mul)
                    px = umd_mul_argb_const(px | xrgb_or, scalar_mul, mr, mg, mb, ma);
                else if (force_a >= 0)
                    px = (px & 0x00FFFFFFu) | force_a_bits;
                umd_write_pixel_fast_blend_argb(rc, &dst[i], px);
                u_fp += du_fp;
            }
        } else {
            for (UINT i = 0u; i < count; ++i) {
                INT tx = (INT)(u_fp >> 32);
                INT ty = (INT)(v_fp >> 32);
                if ((UINT)tx >= tw) {
                    if (addr_u == 0u)
                        tx = (tx < 0) ? 0 : (INT)tw - 1;
                    else {
                        tx %= (INT)tw;
                        if (tx < 0) tx += (INT)tw;
                    }
                }
                if ((UINT)ty >= th) {
                    if (addr_v == 0u)
                        ty = (ty < 0) ? 0 : (INT)th - 1;
                    else {
                        ty %= (INT)th;
                        if (ty < 0) ty += (INT)th;
                    }
                }
                UINT32 px = ((const UINT32 *)(tptr + (SIZE_T)ty * (SIZE_T)tpitch))[tx];
                if (do_mul)
                    px = umd_mul_argb_const(px | xrgb_or, scalar_mul, mr, mg, mb, ma);
                else if (force_a >= 0)
                    px = (px & 0x00FFFFFFu) | force_a_bits;
                umd_write_pixel_fast_blend_argb(rc, &dst[i], px);
                u_fp += du_fp;
                v_fp += dv_fp;
            }
        }
        return;
    }

    /* General affine LINEAR in 32.32 fixed-point with packed integer bilinear. */
    INT64 u_fp = umd_d_to_i64_round((su_chk0 - 0.5) * 4294967296.0);
    INT64 v_fp = umd_d_to_i64_round((sv_chk0 - 0.5) * 4294967296.0);
    INT64 du_fp = umd_d_to_i64_round(dsu_dx * 4294967296.0);
    INT64 dv_fp = umd_d_to_i64_round(dsv_dx * 4294967296.0);

    if (dv_fp == 0) {
        INT y0 = (INT)(v_fp >> 32);
        UINT32 iy = (UINT32)(((UINT64)(v_fp & 0xFFFFFFFFULL) + 0x00800000ULL) >> 24u);
        INT y1;
        if ((UINT)y0 < th - 1u) {
            y1 = y0 + 1;
        } else if (addr_v == 0u) {
            y1 = y0 + 1;
            if (y0 < 0) y0 = 0; else if (y0 >= (INT)th) y0 = (INT)th - 1;
            if (y1 < 0) y1 = 0; else if (y1 >= (INT)th) y1 = (INT)th - 1;
        } else {
            y0 %= (INT)th;
            if (y0 < 0) y0 += (INT)th;
            y1 = (y0 + 1 < (INT)th) ? (y0 + 1) : 0;
        }
        const UINT32 *row0 = (const UINT32 *)(tptr + (SIZE_T)y0 * (SIZE_T)tpitch);
        const UINT32 *row1 = (const UINT32 *)(tptr + (SIZE_T)y1 * (SIZE_T)tpitch);
        BOOLEAN single_row = (iy == 0u || iy == 256u || y0 == y1) ? TRUE : FALSE;
        if (iy == 256u)
            row0 = row1;

        for (UINT i = 0u; i < count; ++i) {
            INT x0 = (INT)(u_fp >> 32);
            UINT32 ix = (UINT32)(((UINT64)(u_fp & 0xFFFFFFFFULL) + 0x00800000ULL) >> 24u);
            INT x1;
            if ((UINT)x0 < tw - 1u) {
                x1 = x0 + 1;
            } else if (addr_u == 0u) {
                x1 = x0 + 1;
                if (x0 < 0) x0 = 0; else if (x0 >= (INT)tw) x0 = (INT)tw - 1;
                if (x1 < 0) x1 = 0; else if (x1 >= (INT)tw) x1 = (INT)tw - 1;
            } else {
                x0 %= (INT)tw;
                if (x0 < 0) x0 += (INT)tw;
                x1 = (x0 + 1 < (INT)tw) ? (x0 + 1) : 0;
            }
            UINT32 px = single_row
                ? umd_lerp_argb(row0[x0], row0[x1], ix)
                : umd_bilinear_argb(row0[x0], row0[x1], row1[x0], row1[x1], ix, iy);
            if (do_mul)
                px = umd_mul_argb_const(px | xrgb_or, scalar_mul, mr, mg, mb, ma);
            else if (force_a >= 0)
                px = (px & 0x00FFFFFFu) | force_a_bits;
            umd_write_pixel_fast_blend_argb(rc, &dst[i], px);
            u_fp += du_fp;
        }
    } else {
        for (UINT i = 0u; i < count; ++i) {
            INT x0 = (INT)(u_fp >> 32);
            UINT32 ix = (UINT32)(((UINT64)(u_fp & 0xFFFFFFFFULL) + 0x00800000ULL) >> 24u);
            INT x1;
            if ((UINT)x0 < tw - 1u) {
                x1 = x0 + 1;
            } else if (addr_u == 0u) {
                x1 = x0 + 1;
                if (x0 < 0) x0 = 0; else if (x0 >= (INT)tw) x0 = (INT)tw - 1;
                if (x1 < 0) x1 = 0; else if (x1 >= (INT)tw) x1 = (INT)tw - 1;
            } else {
                x0 %= (INT)tw;
                if (x0 < 0) x0 += (INT)tw;
                x1 = (x0 + 1 < (INT)tw) ? (x0 + 1) : 0;
            }

            INT y0 = (INT)(v_fp >> 32);
            UINT32 iy = (UINT32)(((UINT64)(v_fp & 0xFFFFFFFFULL) + 0x00800000ULL) >> 24u);
            INT y1;
            if ((UINT)y0 < th - 1u) {
                y1 = y0 + 1;
            } else if (addr_v == 0u) {
                y1 = y0 + 1;
                if (y0 < 0) y0 = 0; else if (y0 >= (INT)th) y0 = (INT)th - 1;
                if (y1 < 0) y1 = 0; else if (y1 >= (INT)th) y1 = (INT)th - 1;
            } else {
                y0 %= (INT)th;
                if (y0 < 0) y0 += (INT)th;
                y1 = (y0 + 1 < (INT)th) ? (y0 + 1) : 0;
            }

            const UINT32 *row0 = (const UINT32 *)(tptr + (SIZE_T)y0 * (SIZE_T)tpitch);
            const UINT32 *row1 = (const UINT32 *)(tptr + (SIZE_T)y1 * (SIZE_T)tpitch);
            UINT32 px = umd_bilinear_argb(row0[x0], row0[x1], row1[x0], row1[x1], ix, iy);
            if (do_mul)
                px = umd_mul_argb_const(px | xrgb_or, scalar_mul, mr, mg, mb, ma);
            else if (force_a >= 0)
                px = (px & 0x00FFFFFFu) | force_a_bits;
            umd_write_pixel_fast_blend_argb(rc, &dst[i], px);
            u_fp += du_fp;
            v_fp += dv_fp;
        }
    }
}

typedef FLOAT  g7_v4f   __attribute__((vector_size(16)));
typedef INT32  g7_v4i32 __attribute__((vector_size(16)));
typedef UINT32 g7_v4u32 __attribute__((vector_size(16)));
typedef UINT16 g7_v8u16 __attribute__((vector_size(16)));
typedef UINT8  g7_v16u8 __attribute__((vector_size(16)));

static inline __attribute__((always_inline)) g7_v4f umd_v4f_abs(g7_v4f v) {
    union { g7_v4f f; g7_v4u32 u; } x;
    x.f = v;
    x.u &= (g7_v4u32){ 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu };
    return x.f;
}

static inline __attribute__((always_inline)) g7_v4f
umd_v4f_select(g7_v4i32 mask, g7_v4f a, g7_v4f b) {
    union { g7_v4f f; g7_v4i32 i; } ua, ub, ur;
    ua.f = a;
    ub.f = b;
    ur.i = (ua.i & mask) | (ub.i & ~mask);
    return ur.f;
}

static inline __attribute__((always_inline)) g7_v4f umd_v4f_sat(g7_v4f v) {
    const g7_v4f zero = { 0.0f, 0.0f, 0.0f, 0.0f };
    const g7_v4f one  = { 1.0f, 1.0f, 1.0f, 1.0f };
    v = umd_v4f_select(v > zero, v, zero);
    v = umd_v4f_select(v < one, v, one);
    return v;
}

static inline __attribute__((always_inline)) g7_v4f umd_v4f_min(g7_v4f a, g7_v4f b) {
    return umd_v4f_select(a < b, a, b);
}

static inline __attribute__((always_inline)) g7_v4f umd_v4f_max(g7_v4f a, g7_v4f b) {
    return umd_v4f_select(a >= b, a, b);
}

static inline __attribute__((always_inline)) UINT32 umd_v4f_to_argb(g7_v4f v) {
    const g7_v4f s255 = { 255.0f, 255.0f, 255.0f, 255.0f };
    const g7_v4f half = { 0.5f, 0.5f, 0.5f, 0.5f };
    g7_v4f c = umd_v4f_sat(v);
    g7_v4i32 iv = __builtin_convertvector(c * s255 + half, g7_v4i32);
    return ((UINT32)iv[3] << 24u) | ((UINT32)iv[0] << 16u) |
           ((UINT32)iv[1] <<  8u) |  (UINT32)iv[2];
}

static inline __attribute__((always_inline)) g7_v4f umd_argb_to_v4f(UINT32 px) {
    const g7_v4f inv255 = { 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f };
    const g7_v16u8 z8 = { 0 };
    const g7_v8u16 z16 = { 0 };
    union { g7_v4u32 u32; g7_v16u8 u8; } raw;
    raw.u32 = (g7_v4u32){ px, 0u, 0u, 0u };
    union { g7_v16u8 u8; g7_v8u16 u16; } w16;
    w16.u8 = __builtin_shufflevector(raw.u8, z8, 0, 16, 1, 16, 2, 16, 3, 16,
                                                 4, 16, 5, 16, 6, 16, 7, 16);
    union { g7_v8u16 u16; g7_v4i32 i32; } w32;
    w32.u16 = __builtin_shufflevector(w16.u16, z16, 2, 8, 1, 8, 0, 8, 3, 8);
    return __builtin_convertvector(w32.i32, g7_v4f) * inv255;
}

static inline __attribute__((always_inline)) g7_v4f
umd_lerp_to_v4f(UINT32 p0, UINT32 p1, UINT32 iw, UINT32 xrgb_or) {
    const g7_v4f inv255 = { 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f };
    const g7_v16u8 z8 = { 0 };
    const g7_v8u16 z16 = { 0 };
    union { g7_v4u32 u32; g7_v16u8 u8; } r0, r1;
    r0.u32 = (g7_v4u32){ p0 | xrgb_or, 0u, 0u, 0u };
    r1.u32 = (g7_v4u32){ p1 | xrgb_or, 0u, 0u, 0u };
    union { g7_v16u8 u8; g7_v8u16 u16; } a, b;
    a.u8 = __builtin_shufflevector(r0.u8, z8, 0, 16, 1, 16, 2, 16, 3, 16,
                                              4, 16, 5, 16, 6, 16, 7, 16);
    b.u8 = __builtin_shufflevector(r1.u8, z8, 0, 16, 1, 16, 2, 16, 3, 16,
                                              4, 16, 5, 16, 6, 16, 7, 16);
    UINT16 omw = (UINT16)(256u - iw);
    UINT16 w = (UINT16)iw;
    g7_v8u16 vomw = { omw, omw, omw, omw, 0u, 0u, 0u, 0u };
    g7_v8u16 vw   = { w,   w,   w,   w,   0u, 0u, 0u, 0u };
    g7_v8u16 v128 = { 128u, 128u, 128u, 128u, 0u, 0u, 0u, 0u };
    g7_v8u16 res  = (a.u16 * vomw + b.u16 * vw + v128) >> 8u;
    union { g7_v8u16 u16; g7_v4i32 i32; } w32;
    w32.u16 = __builtin_shufflevector(res, z16, 2, 8, 1, 8, 0, 8, 3, 8);
    return __builtin_convertvector(w32.i32, g7_v4f) * inv255;
}

static inline __attribute__((always_inline)) g7_v4f
umd_bilinear_to_v4f(UINT32 p00, UINT32 p10, UINT32 p01, UINT32 p11,
                    UINT32 ix, UINT32 iy, UINT32 xrgb_or) {
    const g7_v4f inv255 = { 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f };
    const g7_v16u8 z8 = { 0 };
    const g7_v8u16 z16 = { 0 };
    union { g7_v4u32 u32; g7_v16u8 u8; } rl, rr;
    rl.u32 = (g7_v4u32){ p00 | xrgb_or, p01 | xrgb_or, 0u, 0u };
    rr.u32 = (g7_v4u32){ p10 | xrgb_or, p11 | xrgb_or, 0u, 0u };
    union { g7_v16u8 u8; g7_v8u16 u16; } left, right;
    left.u8  = __builtin_shufflevector(rl.u8, z8, 0, 16, 1, 16, 2, 16, 3, 16,
                                                  4, 16, 5, 16, 6, 16, 7, 16);
    right.u8 = __builtin_shufflevector(rr.u8, z8, 0, 16, 1, 16, 2, 16, 3, 16,
                                                  4, 16, 5, 16, 6, 16, 7, 16);
    UINT16 omx = (UINT16)(256u - ix);
    UINT16 wx  = (UINT16)ix;
    UINT16 omy = (UINT16)(256u - iy);
    UINT16 wy  = (UINT16)iy;
    g7_v8u16 vomx = { omx, omx, omx, omx, omx, omx, omx, omx };
    g7_v8u16 vwx  = { wx,  wx,  wx,  wx,  wx,  wx,  wx,  wx  };
    g7_v8u16 v128 = { 128u, 128u, 128u, 128u, 128u, 128u, 128u, 128u };
    g7_v8u16 h = (left.u16 * vomx + right.u16 * vwx + v128) >> 8u;
    g7_v8u16 bot = __builtin_shufflevector(h, z16, 4, 5, 6, 7, 8, 8, 8, 8);
    g7_v8u16 vomy = { omy, omy, omy, omy, 0u, 0u, 0u, 0u };
    g7_v8u16 vwy  = { wy,  wy,  wy,  wy,  0u, 0u, 0u, 0u };
    g7_v8u16 res = (h * vomy + bot * vwy + v128) >> 8u;
    union { g7_v8u16 u16; g7_v4i32 i32; } w32;
    w32.u16 = __builtin_shufflevector(res, z16, 2, 8, 1, 8, 0, 8, 3, 8);
    return __builtin_convertvector(w32.i32, g7_v4f) * inv255;
}

static __attribute__((noinline)) UINT32
umd_sample_2d_fast_argb_cold(const G7_TEX_VIEW *view, UINT32 border, FLOAT u, FLOAT v) {
    return umd_sample_2d_fast_argb(view, border, u, v);
}

static inline __attribute__((always_inline)) void
umd_ps_batch4_read_src(const g7_v4f r[UMD_SM2_MAX_TEMPS][4],
                       const FLOAT eff_consts[UMD_SM2_MAX_PS_CONSTS][4],
                       const g7_v4f v0_b[4],
                       const g7_v4f v1_b[4],
                       const g7_v4f tc_b[UMD_SM2_MAX_PS_TEX][4],
                       G7_SM2_SRC src,
                       g7_v4f tmp[4],
                       const g7_v4f **out_ptr) {
    UINT8 rt = src.reg_type;
    UINT8 rn = src.reg_num;
    UINT swz = (UINT)src.swizzle;
    UINT8 mod = src.src_mod;

    if (rt == (UINT8)G7_SM2_REG_CONST) {
        const FLOAT *c = eff_consts[rn];
        g7_v4f v;
        if (swz == G7_SM2_SWZ_IDENTITY) {
            v = (g7_v4f){ c[0], c[1], c[2], c[3] };
        } else if (G7_SM2_SWZ_IS_REP(swz)) {
            FLOAT s = c[swz & 3u];
            v = (g7_v4f){ s, s, s, s };
        } else {
            v = (g7_v4f){
                c[swz & 3u],
                c[(swz >> 2u) & 3u],
                c[(swz >> 4u) & 3u],
                c[(swz >> 6u) & 3u]
            };
        }
        if (mod != (UINT8)G7_SM2_SRCMOD_NONE) {
            if (mod == (UINT8)G7_SM2_SRCMOD_NEG)
                v = -v;
            else if (mod == (UINT8)G7_SM2_SRCMOD_COMP)
                v = (g7_v4f){ 1.0f, 1.0f, 1.0f, 1.0f } - v;
            else if (mod == (UINT8)G7_SM2_SRCMOD_ABS)
                v = umd_v4f_abs(v);
            else
                v = -umd_v4f_abs(v);
        }
        tmp[0] = v; tmp[1] = v; tmp[2] = v; tmp[3] = v;
        *out_ptr = tmp;
        return;
    }

    const g7_v4f *base = (rt == (UINT8)G7_SM2_REG_TEMP)    ? r[rn] :
                         (rt == (UINT8)G7_SM2_REG_TEXTURE) ? tc_b[rn] :
                         (rn == 0u)                        ? v0_b : v1_b;
    if (mod == (UINT8)G7_SM2_SRCMOD_NONE && swz == G7_SM2_SWZ_IDENTITY) {
        *out_ptr = base;
        return;
    }
    if (swz == G7_SM2_SWZ_IDENTITY) {
        if (mod == (UINT8)G7_SM2_SRCMOD_NEG) {
            for (UINT p = 0u; p < 4u; ++p) tmp[p] = -base[p];
        } else if (mod == (UINT8)G7_SM2_SRCMOD_COMP) {
            const g7_v4f one = { 1.0f, 1.0f, 1.0f, 1.0f };
            for (UINT p = 0u; p < 4u; ++p) tmp[p] = one - base[p];
        } else if (mod == (UINT8)G7_SM2_SRCMOD_ABS) {
            for (UINT p = 0u; p < 4u; ++p) tmp[p] = umd_v4f_abs(base[p]);
        } else {
            for (UINT p = 0u; p < 4u; ++p) tmp[p] = -umd_v4f_abs(base[p]);
        }
        *out_ptr = tmp;
        return;
    }
    const FLOAT *bp = (const FLOAT *)base;
    UINT l0 = swz & 3u, l1 = (swz >> 2u) & 3u, l2 = (swz >> 4u) & 3u, l3 = (swz >> 6u) & 3u;
    if (mod == (UINT8)G7_SM2_SRCMOD_NONE) {
        if (swz == 0xEEu) {
            for (UINT p = 0u; p < 4u; ++p)
                tmp[p] = __builtin_shufflevector(base[p], base[p], 2, 3, 2, 3);
        } else if (swz == 0x4Eu) {
            for (UINT p = 0u; p < 4u; ++p)
                tmp[p] = __builtin_shufflevector(base[p], base[p], 2, 3, 0, 1);
        } else {
            for (UINT p = 0u; p < 4u; ++p) {
                const FLOAT *b = bp + 4u * p;
                tmp[p] = (g7_v4f){ b[l0], b[l1], b[l2], b[l3] };
            }
        }
    } else if (mod == (UINT8)G7_SM2_SRCMOD_NEG) {
        for (UINT p = 0u; p < 4u; ++p) {
            const FLOAT *b = bp + 4u * p;
            tmp[p] = -(g7_v4f){ b[l0], b[l1], b[l2], b[l3] };
        }
    } else if (mod == (UINT8)G7_SM2_SRCMOD_COMP) {
        const g7_v4f one = { 1.0f, 1.0f, 1.0f, 1.0f };
        for (UINT p = 0u; p < 4u; ++p) {
            const FLOAT *b = bp + 4u * p;
            tmp[p] = one - (g7_v4f){ b[l0], b[l1], b[l2], b[l3] };
        }
    } else if (mod == (UINT8)G7_SM2_SRCMOD_ABS) {
        for (UINT p = 0u; p < 4u; ++p) {
            const FLOAT *b = bp + 4u * p;
            tmp[p] = umd_v4f_abs((g7_v4f){ b[l0], b[l1], b[l2], b[l3] });
        }
    } else {
        for (UINT p = 0u; p < 4u; ++p) {
            const FLOAT *b = bp + 4u * p;
            tmp[p] = -umd_v4f_abs((g7_v4f){ b[l0], b[l1], b[l2], b[l3] });
        }
    }
    *out_ptr = tmp;
}

static inline __attribute__((always_inline)) void
umd_ps_batch4_apply_dst_mod(g7_v4f dst[4], const g7_v4f val[4], G7_SM2_DST d) {
    UINT8 wm = d.write_mask;
    UINT8 dmod = d.dst_mod;
    UINT8 sat = (UINT8)(dmod & G7_SM2_DSTMOD_SAT);
    UINT8 shift = (UINT8)((dmod & G7_SM2_DSTMOD_SHIFT_MASK) >> G7_SM2_DSTMOD_SHIFT_SHIFT);
    if (!shift) {
        if (wm == 0x0Fu) {
            if (!sat) {
                for (UINT p = 0u; p < 4u; ++p) dst[p] = val[p];
            } else {
                for (UINT p = 0u; p < 4u; ++p) dst[p] = umd_v4f_sat(val[p]);
            }
            return;
        }
        g7_v4i32 wmask = {
            (wm & 1u) ? -1 : 0, (wm & 2u) ? -1 : 0,
            (wm & 4u) ? -1 : 0, (wm & 8u) ? -1 : 0
        };
        if (!sat) {
            for (UINT p = 0u; p < 4u; ++p)
                dst[p] = umd_v4f_select(wmask, val[p], dst[p]);
        } else {
            for (UINT p = 0u; p < 4u; ++p)
                dst[p] = umd_v4f_select(wmask, umd_v4f_sat(val[p]), dst[p]);
        }
    } else {
        FLOAT sc = umd_sm2_dst_shift_scale(shift);
        g7_v4f vsc = { sc, sc, sc, sc };
        g7_v4i32 wmask = {
            (wm & 1u) ? -1 : 0, (wm & 2u) ? -1 : 0,
            (wm & 4u) ? -1 : 0, (wm & 8u) ? -1 : 0
        };
        if (!sat) {
            for (UINT p = 0u; p < 4u; ++p)
                dst[p] = umd_v4f_select(wmask, val[p] * vsc, dst[p]);
        } else {
            for (UINT p = 0u; p < 4u; ++p)
                dst[p] = umd_v4f_select(wmask, umd_v4f_sat(val[p] * vsc), dst[p]);
        }
    }
}

static __attribute__((noinline)) void
umd_shade_span_ps_batch4(const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                         UINT32 *dst_px, UINT quad_count, UINT need_zero_temps,
                         FLOAT tc[UMD_SM2_TEX_COMPONENTS],
                         const UINT8 tc_step_idx[UMD_SM2_TEX_COMPONENTS],
                         const FLOAT dtc_dx_f[UMD_SM2_TEX_COMPONENTS],
                         UINT tc_step_cnt,
                         FLOAT v0_col[4], BOOLEAN interp_v0,
                         FLOAT v0_cur_f[4], const FLOAT dv0_dx_f[4],
                         FLOAT v1_col[4], BOOLEAN interp_v1,
                         FLOAT v1_cur_f[4], const FLOAT dv1_dx_f[4]) {
    const G7_SM2_PROGRAM *prog = &st->ps->program;
    const G7_SM2_INSN *insns = prog->insns;
    UINT insn_count = prog->insn_count;
    UINT8 tc_mask = rc->tc_mask;
    const FLOAT (*eff_consts)[4] = rc->ps_eff_consts;

    g7_v4f r[UMD_SM2_MAX_TEMPS][4];
    g7_v4f tc_b[UMD_SM2_MAX_PS_TEX][4];
    g7_v4f tc_step4[UMD_SM2_MAX_PS_TEX];
    g7_v4f v0_b[4];
    g7_v4f v1_b[4];
    g7_v4f oc0[4];
    g7_v4f t0[4], t1[4], t2[4], tmp_res[4];

    if (!interp_v0) {
        g7_v4f c0 = { v0_col[0], v0_col[1], v0_col[2], v0_col[3] };
        v0_b[0] = c0; v0_b[1] = c0; v0_b[2] = c0; v0_b[3] = c0;
    }
    if (!interp_v1) {
        g7_v4f c1 = { v1_col[0], v1_col[1], v1_col[2], v1_col[3] };
        v1_b[0] = c1; v1_b[1] = c1; v1_b[2] = c1; v1_b[3] = c1;
    }

    UINT8 tc_step_stage_mask = 0u;
    for (UINT ti = 0u; ti < G7_TEXTURE_INPUTS; ++ti) {
        tc_step4[ti] = (g7_v4f){ 0.0f, 0.0f, 0.0f, 0.0f };
        if ((tc_mask & (1u << ti)) != 0u) {
            const FLOAT *src_tc = tc + 4u * ti;
            g7_v4f base = { src_tc[0], src_tc[1], src_tc[2], src_tc[3] };
            tc_b[ti][0] = base; tc_b[ti][1] = base;
            tc_b[ti][2] = base; tc_b[ti][3] = base;
        }
    }
    for (UINT k = 0u; k < tc_step_cnt; ++k) {
        UINT j = tc_step_idx[k];
        UINT ti = j >> 2u;
        UINT ch = j & 3u;
        FLOAT dv = dtc_dx_f[k];
        FLOAT v = tc[j];
        tc_b[ti][0][ch] = v;
        tc_b[ti][1][ch] = v + dv;
        tc_b[ti][2][ch] = v + dv + dv;
        tc_b[ti][3][ch] = v + dv + dv + dv;
        tc_step4[ti][ch] = dv * 4.0f;
        tc_step_stage_mask |= (UINT8)(1u << ti);
    }

    g7_v4f v0_cur_v = { v0_cur_f[0], v0_cur_f[1], v0_cur_f[2], v0_cur_f[3] };
    g7_v4f dv0_dx_v = { dv0_dx_f[0], dv0_dx_f[1], dv0_dx_f[2], dv0_dx_f[3] };
    g7_v4f v1_cur_v = { v1_cur_f[0], v1_cur_f[1], v1_cur_f[2], v1_cur_f[3] };
    g7_v4f dv1_dx_v = { dv1_dx_f[0], dv1_dx_f[1], dv1_dx_f[2], dv1_dx_f[3] };

    for (UINT q = 0u; q < quad_count; ++q) {
        if (interp_v0) {
            for (UINT p = 0u; p < 4u; ++p) {
                v0_b[p] = umd_v4f_sat(v0_cur_v);
                v0_cur_v += dv0_dx_v;
            }
        }
        if (interp_v1) {
            for (UINT p = 0u; p < 4u; ++p) {
                v1_b[p] = umd_v4f_sat(v1_cur_v);
                v1_cur_v += dv1_dx_v;
            }
        }

        if (need_zero_temps != 0u) {
            const g7_v4f zv = { 0.0f, 0.0f, 0.0f, 0.0f };
            UINT zm = need_zero_temps;
            for (UINT k = 0u; zm != 0u; ++k, zm >>= 1u) {
                if ((zm & 1u) != 0u) {
                    r[k][0] = zv; r[k][1] = zv; r[k][2] = zv; r[k][3] = zv;
                }
            }
        }

        for (UINT i = 0u; i < insn_count; ++i) {
            const G7_SM2_INSN *in = &insns[i];
            UINT8 op = in->op;
            if (op == (UINT8)G7_SM2_OP_NOP)
                continue;

            const g7_v4f *s0;
            umd_ps_batch4_read_src(r, eff_consts, v0_b, v1_b, tc_b, in->src[0], t0, &s0);

            BOOLEAN direct_dst = (in->dst.write_mask == 0x0Fu &&
                                  (in->dst.dst_mod & (G7_SM2_DSTMOD_SAT | G7_SM2_DSTMOD_SHIFT_MASK)) == 0u)
                                     ? TRUE : FALSE;
            g7_v4f *dst_buf = direct_dst
                ? ((in->dst.reg_type == (UINT8)G7_SM2_REG_TEMP) ? r[in->dst.reg_num] : oc0)
                : tmp_res;

            if (op == (UINT8)G7_SM2_OP_TEXLD) {
                UINT8 sreg = in->src[1].reg_num;
                const G7_TEX_VIEW *view = &rc->tex[sreg];
                UINT32 border = st->tss[view->stage][D3DDDITSS_BORDERCOLOR];
                UINT sswz = (UINT)in->src[1].swizzle;
                if (sswz == G7_SM2_SWZ_IDENTITY) {
                    const UINT8 *tptr = view->sub0.ptr;
                    UINT tw = view->sub0.width, th = view->sub0.height, tpitch = view->sub0.pitch;
                    FLOAT ftw = (FLOAT)tw, fth = (FLOAT)th;
                    UINT32 xrgb_or = view->fast_xrgb ? 0xFF000000u : 0u;
                    if (view->fast_mode == 1u) {
                        for (UINT p = 0u; p < 4u; ++p) {
                            FLOAT fx = s0[p][0] * ftw;
                            FLOAT fy = s0[p][1] * fth;
                            UINT32 px;
                            if (fx >= 0.0f && fx < ftw && fy >= 0.0f && fy < fth) {
                                px = ((const UINT32 *)(tptr + (SIZE_T)(UINT)fy * (SIZE_T)tpitch))[(UINT)fx] | xrgb_or;
                            } else {
                                px = umd_sample_2d_fast_argb_cold(view, border, s0[p][0], s0[p][1]);
                            }
                            dst_buf[p] = umd_argb_to_v4f(px);
                        }
                    } else {
                        FLOAT ftw1 = (FLOAT)(tw - 1u), fth1 = (FLOAT)(th - 1u);
                        for (UINT p = 0u; p < 4u; ++p) {
                            FLOAT fx = s0[p][0] * ftw - 0.5f;
                            FLOAT fy = s0[p][1] * fth - 0.5f;
                            if (fx >= 0.0f && fx < ftw1 && fy >= 0.0f && fy < fth1) {
                                UINT x0 = (UINT)fx;
                                UINT y0 = (UINT)fy;
                                UINT32 ix = (UINT32)((fx - (FLOAT)x0) * 256.0f + 0.5f);
                                UINT32 iy = (UINT32)((fy - (FLOAT)y0) * 256.0f + 0.5f);
                                const UINT32 *r0 = (const UINT32 *)(tptr + (SIZE_T)y0 * (SIZE_T)tpitch);
                                if (iy == 0u) {
                                    dst_buf[p] = (ix == 0u)
                                        ? umd_argb_to_v4f(r0[x0] | xrgb_or)
                                        : umd_lerp_to_v4f(r0[x0], r0[x0 + 1u], ix, xrgb_or);
                                } else if (iy == 256u) {
                                    const UINT32 *r1 = (const UINT32 *)((const UINT8 *)r0 + tpitch);
                                    dst_buf[p] = (ix == 0u)
                                        ? umd_argb_to_v4f(r1[x0] | xrgb_or)
                                        : umd_lerp_to_v4f(r1[x0], r1[x0 + 1u], ix, xrgb_or);
                                } else if (ix == 0u) {
                                    const UINT32 *r1 = (const UINT32 *)((const UINT8 *)r0 + tpitch);
                                    dst_buf[p] = umd_lerp_to_v4f(r0[x0], r1[x0], iy, xrgb_or);
                                } else {
                                    const UINT32 *r1 = (const UINT32 *)((const UINT8 *)r0 + tpitch);
                                    dst_buf[p] = umd_bilinear_to_v4f(r0[x0], r0[x0 + 1u],
                                                                     r1[x0], r1[x0 + 1u],
                                                                     ix, iy, xrgb_or);
                                }
                            } else {
                                UINT32 px = umd_sample_2d_fast_argb_cold(view, border, s0[p][0], s0[p][1]);
                                dst_buf[p] = umd_argb_to_v4f(px);
                            }
                        }
                    }
                } else {
                    UINT l0 = sswz & 3u, l1 = (sswz >> 2u) & 3u,
                         l2 = (sswz >> 4u) & 3u, l3 = (sswz >> 6u) & 3u;
                    for (UINT p = 0u; p < 4u; ++p) {
                        UINT32 px = umd_sample_2d_fast_argb_cold(view, border, s0[p][0], s0[p][1]);
                        g7_v4f tx = umd_argb_to_v4f(px);
                        dst_buf[p] = (g7_v4f){ tx[l0], tx[l1], tx[l2], tx[l3] };
                    }
                }
            } else {
                const g7_v4f *s1 = NULL;
                const g7_v4f *s2 = NULL;
                if (in->src_count >= 2u)
                    umd_ps_batch4_read_src(r, eff_consts, v0_b, v1_b, tc_b, in->src[1], t1, &s1);
                if (in->src_count >= 3u)
                    umd_ps_batch4_read_src(r, eff_consts, v0_b, v1_b, tc_b, in->src[2], t2, &s2);

                switch (op) {
                case G7_SM2_OP_MOV:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = s0[p];
                    break;
                case G7_SM2_OP_ADD:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = s0[p] + s1[p];
                    break;
                case G7_SM2_OP_SUB:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = s0[p] - s1[p];
                    break;
                case G7_SM2_OP_MUL:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = s0[p] * s1[p];
                    break;
                case G7_SM2_OP_MAD:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = s0[p] * s1[p] + s2[p];
                    break;
                case G7_SM2_OP_LRP:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = s0[p] * (s1[p] - s2[p]) + s2[p];
                    break;
                case G7_SM2_OP_DP3:
                    for (UINT p = 0u; p < 4u; ++p) {
                        g7_v4f m = s0[p] * s1[p];
                        FLOAT d = m[0] + m[1] + m[2];
                        dst_buf[p] = (g7_v4f){ d, d, d, d };
                    }
                    break;
                case G7_SM2_OP_DP4:
                    for (UINT p = 0u; p < 4u; ++p) {
                        g7_v4f m = s0[p] * s1[p];
                        FLOAT d = m[0] + m[1] + m[2] + m[3];
                        dst_buf[p] = (g7_v4f){ d, d, d, d };
                    }
                    break;
                case G7_SM2_OP_DP2ADD:
                    for (UINT p = 0u; p < 4u; ++p) {
                        FLOAT d = s0[p][0] * s1[p][0] + s0[p][1] * s1[p][1] + s2[p][0];
                        dst_buf[p] = (g7_v4f){ d, d, d, d };
                    }
                    break;
                case G7_SM2_OP_MIN:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = umd_v4f_min(s0[p], s1[p]);
                    break;
                case G7_SM2_OP_MAX:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = umd_v4f_max(s0[p], s1[p]);
                    break;
                case G7_SM2_OP_CMP: {
                    const g7_v4f zv = { 0.0f, 0.0f, 0.0f, 0.0f };
                    for (UINT p = 0u; p < 4u; ++p)
                        dst_buf[p] = umd_v4f_select(s0[p] >= zv, s1[p], s2[p]);
                    break;
                }
                case G7_SM2_OP_CND: {
                    const g7_v4f hv = { 0.5f, 0.5f, 0.5f, 0.5f };
                    for (UINT p = 0u; p < 4u; ++p)
                        dst_buf[p] = umd_v4f_select(s0[p] > hv, s1[p], s2[p]);
                    break;
                }
                case G7_SM2_OP_ABS:
                    for (UINT p = 0u; p < 4u; ++p) dst_buf[p] = umd_v4f_abs(s0[p]);
                    break;
                default:
                    break;
                }
            }

            if (!direct_dst) {
                g7_v4f *real_dst = (in->dst.reg_type == (UINT8)G7_SM2_REG_TEMP)
                                       ? r[in->dst.reg_num] : oc0;
                umd_ps_batch4_apply_dst_mod(real_dst, tmp_res, in->dst);
            }
        }

        if (rc->fast_blend == 0u) {
            UINT32 xmask = rc->rt_is_xrgb ? 0xFF000000u : 0u;
            dst_px[0] = umd_v4f_to_argb(oc0[0]) | xmask;
            dst_px[1] = umd_v4f_to_argb(oc0[1]) | xmask;
            dst_px[2] = umd_v4f_to_argb(oc0[2]) | xmask;
            dst_px[3] = umd_v4f_to_argb(oc0[3]) | xmask;
        } else {
            umd_write_pixel_fast_blend_argb(rc, &dst_px[0], umd_v4f_to_argb(oc0[0]));
            umd_write_pixel_fast_blend_argb(rc, &dst_px[1], umd_v4f_to_argb(oc0[1]));
            umd_write_pixel_fast_blend_argb(rc, &dst_px[2], umd_v4f_to_argb(oc0[2]));
            umd_write_pixel_fast_blend_argb(rc, &dst_px[3], umd_v4f_to_argb(oc0[3]));
        }
        dst_px += 4u;

        if (tc_step_stage_mask != 0u) {
            UINT m = tc_step_stage_mask;
            for (UINT ti = 0u; m != 0u; ++ti, m >>= 1u) {
                if ((m & 1u) != 0u) {
                    g7_v4f s4 = tc_step4[ti];
                    tc_b[ti][0] += s4;
                    tc_b[ti][1] += s4;
                    tc_b[ti][2] += s4;
                    tc_b[ti][3] += s4;
                }
            }
        }
    }

    if (tc_step_cnt != 0u) {
        for (UINT k = 0u; k < tc_step_cnt; ++k) {
            UINT j = tc_step_idx[k];
            tc[j] = tc_b[j >> 2u][0][j & 3u];
        }
    }
    if (interp_v0) {
        v0_cur_f[0] = v0_cur_v[0]; v0_cur_f[1] = v0_cur_v[1];
        v0_cur_f[2] = v0_cur_v[2]; v0_cur_f[3] = v0_cur_v[3];
    }
    if (interp_v1) {
        v1_cur_f[0] = v1_cur_v[0]; v1_cur_f[1] = v1_cur_v[1];
        v1_cur_f[2] = v1_cur_v[2]; v1_cur_f[3] = v1_cur_v[3];
    }
}

static BOOLEAN umd_ps_can_batch4(const G7_RASTER_CTX *rc, const G7_SM2_PROGRAM *prog,
                                 UINT *out_need_zero_temps) {
    const G7_SM2_INFO *pinfo = &prog->info;
    if (!rc->fast_write || rc->fast_blend >= 3u ||
        (pinfo->flags & (G7_SM2_FLAG_HAS_FLOW | G7_SM2_FLAG_HAS_TEXKILL |
                         G7_SM2_FLAG_HAS_ODEPTH | G7_SM2_FLAG_HAS_TEXLDP |
                         G7_SM2_FLAG_HAS_TEXLDB)) != 0u ||
        pinfo->oc0_wmask != 0x0Fu || prog->insn_count == 0u)
        return FALSE;

    UINT written_full = 0u;
    UINT need_zero = 0u;
    for (UINT i = 0u; i < prog->insn_count; ++i) {
        const G7_SM2_INSN *in = &prog->insns[i];
        UINT8 op = in->op;
        if (op == (UINT8)G7_SM2_OP_NOP)
            continue;
        if (op != (UINT8)G7_SM2_OP_TEXLD && op != (UINT8)G7_SM2_OP_MOV &&
            op != (UINT8)G7_SM2_OP_ADD && op != (UINT8)G7_SM2_OP_SUB &&
            op != (UINT8)G7_SM2_OP_MUL && op != (UINT8)G7_SM2_OP_MAD &&
            op != (UINT8)G7_SM2_OP_LRP && op != (UINT8)G7_SM2_OP_DP3 &&
            op != (UINT8)G7_SM2_OP_DP4 && op != (UINT8)G7_SM2_OP_DP2ADD &&
            op != (UINT8)G7_SM2_OP_MIN && op != (UINT8)G7_SM2_OP_MAX &&
            op != (UINT8)G7_SM2_OP_CMP && op != (UINT8)G7_SM2_OP_CND &&
            op != (UINT8)G7_SM2_OP_ABS)
            return FALSE;

        if (in->dst.reg_type != (UINT8)G7_SM2_REG_TEMP &&
            in->dst.reg_type != (UINT8)G7_SM2_REG_COLOROUT)
            return FALSE;
        if (in->dst.reg_type == (UINT8)G7_SM2_REG_TEMP && in->dst.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;

        UINT nsrc = (op == (UINT8)G7_SM2_OP_TEXLD) ? 1u : (UINT)in->src_count;
        if (op == (UINT8)G7_SM2_OP_TEXLD) {
            if (in->ctrl != G7_SM2_TEXLD_NORMAL ||
                in->src[1].reg_type != (UINT8)G7_SM2_REG_SAMPLER ||
                in->src[1].reg_num >= G7_TEXTURE_INPUTS)
                return FALSE;
            UINT8 sreg = in->src[1].reg_num;
            UINT8 stype = pinfo->ps_sampler_type[sreg];
            if (stype != (UINT8)G7_SM2_SAMPLER_NONE && stype != (UINT8)G7_SM2_SAMPLER_2D)
                return FALSE;
            if (rc->tex[sreg].fast_mode == 0u || !rc->tex[sreg].subs)
                return FALSE;
        }
        for (UINT s = 0u; s < nsrc; ++s) {
            UINT8 sm = in->src[s].src_mod;
            if (sm != (UINT8)G7_SM2_SRCMOD_NONE && sm != (UINT8)G7_SM2_SRCMOD_NEG &&
                sm != (UINT8)G7_SM2_SRCMOD_COMP && sm != (UINT8)G7_SM2_SRCMOD_ABS &&
                sm != (UINT8)G7_SM2_SRCMOD_ABSNEG)
                return FALSE;
            if (in->src[s].reg_type == (UINT8)G7_SM2_REG_TEMP) {
                if (in->src[s].reg_num >= UMD_SM2_MAX_TEMPS)
                    return FALSE;
                if ((written_full & (1u << in->src[s].reg_num)) == 0u)
                    need_zero |= (1u << in->src[s].reg_num);
            }
        }
        if (in->dst.reg_type == (UINT8)G7_SM2_REG_TEMP) {
            if (in->dst.write_mask == 0x0Fu)
                written_full |= (1u << in->dst.reg_num);
            else if ((written_full & (1u << in->dst.reg_num)) == 0u)
                need_zero |= (1u << in->dst.reg_num);
        }
    }
    *out_need_zero_temps = need_zero;
    return TRUE;
}

enum {
    G7_FAST_SPAN_NONE = 0,
    G7_FAST_SPAN_TEX,
    G7_FAST_SPAN_TEX_MUL,
    G7_FAST_SPAN_SOLID
};

typedef struct {
    const G7_RASTER_CTX     *rc;
    const G7_PIPELINE_STATE *st;
    const G7_SW_VERT        *v0;
    const G7_SW_VERT        *v1;
    const G7_SW_VERT        *v2;
    LONG                     min_x, max_x, min_y, max_y;
    double                   v0x, v2x;
    double                   de1_x, de2_x, inv_area;
    double                   vx_e[3], vy_e[3], dx_e[3], dy_e[3];
    BOOLEAN                  tl_e[3];
    UINT                     fast_span_mode;
    const G7_TEX_VIEW       *fast_view;
    INT                      fast_force_a;
    UINT32                   solid_argb;
    UINT32                   fast_mr, fast_mg, fast_mb, fast_ma;
    BOOLEAN                  fast_mul_scalar;
    double                   fast_u0, fast_du_w1, fast_du_w2, fast_du_dx;
    double                   fast_v0, fast_dv_w1, fast_dv_w2, fast_dv_dx;
    UINT8                    tc_step_idx[UMD_SM2_TEX_COMPONENTS];
    FLOAT                    dtc_dx_f[UMD_SM2_TEX_COMPONENTS];
    FLOAT                    tc_init[UMD_SM2_TEX_COMPONENTS];
    UINT                     tc_step_cnt;
    FLOAT                    v0_col[4];
    FLOAT                    dv0_dx_f[4];
    BOOLEAN                  interp_v0;
    FLOAT                    v1_col[4];
    FLOAT                    dv1_dx_f[4];
    BOOLEAN                  interp_v1;
    BOOLEAN                  can_batch4;
    UINT                     batch4_zero_temps;
    LONG                     strip;
    volatile LONG            next_y;
} G7_AFFINE_JOB;

static __attribute__((noinline)) void
umd_raster_affine_band(const G7_AFFINE_JOB *job, LONG y_start, LONG y_end) {
    const G7_RASTER_CTX *rc = job->rc;
    const G7_PIPELINE_STATE *st = job->st;
    const G7_SW_VERT *v0 = job->v0;
    const G7_SW_VERT *v1 = job->v1;
    const G7_SW_VERT *v2 = job->v2;
    LONG min_x = job->min_x;
    LONG max_x = job->max_x;
    double v0x = job->v0x, v2x = job->v2x;
    double de1_x = job->de1_x, de2_x = job->de2_x, inv_area = job->inv_area;
    UINT fast_span_mode = job->fast_span_mode;
    UINT tc_step_cnt = job->tc_step_cnt;
    BOOLEAN interp_v0 = job->interp_v0;
    BOOLEAN interp_v1 = job->interp_v1;

    FLOAT tc[UMD_SM2_TEX_COMPONENTS];
    FLOAT v0_col[4], v0_cur_f[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    FLOAT v1_col[4], v1_cur_f[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (fast_span_mode == G7_FAST_SPAN_NONE) {
        for (UINT j = 0u; j < UMD_SM2_TEX_COMPONENTS; ++j)
            tc[j] = job->tc_init[j];
        for (UINT c = 0u; c < 4u; ++c) {
            v0_col[c] = job->v0_col[c];
            v1_col[c] = job->v1_col[c];
        }
    }

    for (LONG py = y_start; py < y_end; ++py) {
        double y = (double)py;
        double base_y[3] = {
            job->dy_e[0] * (y - job->vy_e[0]),
            job->dy_e[1] * (y - job->vy_e[1]),
            job->dy_e[2] * (y - job->vy_e[2])
        };

        /* Analytic exact [xl, xr) span clipping preserving exact D3D9 top-left rule. */
        LONG xl = min_x;
        LONG xr = max_x;
        BOOLEAN skip_row = FALSE;
        for (UINT ei = 0u; ei < 3u; ++ei) {
            double de_x = job->dx_e[ei];
            double vx = job->vx_e[ei];
            double by = base_y[ei];
            BOOLEAN tl = job->tl_e[ei];
            double e_l = by + de_x * ((double)xl - vx);
            if (de_x == 0.0) {
                if (!umd_edge_in(e_l, tl)) {
                    skip_row = TRUE;
                    break;
                }
            } else if (de_x > 0.0) {
                if (!umd_edge_in(e_l, tl)) {
                    double dx = -e_l / de_x;
                    double max_span = (double)(xr - xl);
                    if (!(dx < max_span + 1.0)) {
                        skip_row = TRUE;
                        break;
                    }
                    if (dx < 0.0) dx = 0.0;
                    LONG cand = xl + (LONG)dx;
                    if (cand > xr) cand = xr;
                    while (cand > xl && umd_edge_in(by + de_x * ((double)(cand - 1) - vx), tl))
                        cand--;
                    while (cand < xr && !umd_edge_in(by + de_x * ((double)cand - vx), tl))
                        cand++;
                    xl = cand;
                    if (xl >= xr) {
                        skip_row = TRUE;
                        break;
                    }
                }
            } else {
                if (!umd_edge_in(e_l, tl)) {
                    skip_row = TRUE;
                    break;
                }
                double e_r = by + de_x * ((double)(xr - 1) - vx);
                if (!umd_edge_in(e_r, tl)) {
                    double dx = -e_l / de_x;
                    double max_span = (double)(xr - xl);
                    LONG cand;
                    if (dx >= max_span)
                        cand = xr;
                    else if (dx < 0.0)
                        cand = xl;
                    else
                        cand = xl + (LONG)dx + 1;
                    if (cand > xr) cand = xr;
                    while (cand < xr && umd_edge_in(by + de_x * ((double)cand - vx), tl))
                        cand++;
                    while (cand > xl && !umd_edge_in(by + de_x * ((double)(cand - 1) - vx), tl))
                        cand--;
                    xr = cand;
                    if (xl >= xr) {
                        skip_row = TRUE;
                        break;
                    }
                }
            }
        }
        if (skip_row || xl >= xr)
            continue;

        UINT count = (UINT)(xr - xl);
        UINT32 *dst_row = (UINT32 *)(rc->rt_ptr + (SIZE_T)py * (SIZE_T)rc->rt_pitch);

        if (fast_span_mode == G7_FAST_SPAN_SOLID) {
            umd_span_write_solid(rc, &dst_row[xl], count, job->solid_argb);
            continue;
        }

        double x0 = (double)xl;
        double w1_xl = (base_y[1] + de1_x * (x0 - v2x)) * inv_area;
        double w2_xl = (base_y[2] + de2_x * (x0 - v0x)) * inv_area;

        if (fast_span_mode == G7_FAST_SPAN_TEX || fast_span_mode == G7_FAST_SPAN_TEX_MUL) {
            double u_xl = job->fast_u0 + job->fast_du_w1 * w1_xl + job->fast_du_w2 * w2_xl;
            double v_xl = job->fast_v0 + job->fast_dv_w1 * w1_xl + job->fast_dv_w2 * w2_xl;
            umd_span_tex_affine(rc, job->fast_view, &dst_row[xl], count,
                                u_xl, v_xl, job->fast_du_dx, job->fast_dv_dx,
                                job->fast_force_a,
                                (fast_span_mode == G7_FAST_SPAN_TEX_MUL) ? TRUE : FALSE,
                                job->fast_mul_scalar, job->fast_mr, job->fast_mg,
                                job->fast_mb, job->fast_ma,
                                st->tss[job->fast_view->stage][D3DDDITSS_BORDERCOLOR]);
            continue;
        }

        /* General affine PS scanline: exact double init at xl, pure FLOAT inner stepping. */
        for (UINT k = 0u; k < tc_step_cnt; ++k) {
            UINT j = job->tc_step_idx[k];
            double a0 = (double)v0->uv.c[j];
            tc[j] = (FLOAT)(a0 + ((double)v1->uv.c[j] - a0) * w1_xl +
                                 ((double)v2->uv.c[j] - a0) * w2_xl);
        }
        if (interp_v0) {
            v0_cur_f[0] = (FLOAT)((double)v0->r + ((double)v1->r - (double)v0->r) * w1_xl + ((double)v2->r - (double)v0->r) * w2_xl);
            v0_cur_f[1] = (FLOAT)((double)v0->g + ((double)v1->g - (double)v0->g) * w1_xl + ((double)v2->g - (double)v0->g) * w2_xl);
            v0_cur_f[2] = (FLOAT)((double)v0->b + ((double)v1->b - (double)v0->b) * w1_xl + ((double)v2->b - (double)v0->b) * w2_xl);
            v0_cur_f[3] = (FLOAT)((double)v0->a + ((double)v1->a - (double)v0->a) * w1_xl + ((double)v2->a - (double)v0->a) * w2_xl);
        }
        if (interp_v1) {
            v1_cur_f[0] = (FLOAT)((double)v0->sr + ((double)v1->sr - (double)v0->sr) * w1_xl + ((double)v2->sr - (double)v0->sr) * w2_xl);
            v1_cur_f[1] = (FLOAT)((double)v0->sg + ((double)v1->sg - (double)v0->sg) * w1_xl + ((double)v2->sg - (double)v0->sg) * w2_xl);
            v1_cur_f[2] = (FLOAT)((double)v0->sb + ((double)v1->sb - (double)v0->sb) * w1_xl + ((double)v2->sb - (double)v0->sb) * w2_xl);
            v1_cur_f[3] = (FLOAT)((double)v0->sa + ((double)v1->sa - (double)v0->sa) * w1_xl + ((double)v2->sa - (double)v0->sa) * w2_xl);
        }

        LONG px = xl;
        if (job->can_batch4 && count >= 4u) {
            UINT quads = count >> 2u;
            umd_shade_span_ps_batch4(rc, st, &dst_row[xl], quads, job->batch4_zero_temps,
                                     tc, job->tc_step_idx, job->dtc_dx_f, tc_step_cnt,
                                     v0_col, interp_v0, v0_cur_f, job->dv0_dx_f,
                                     v1_col, interp_v1, v1_cur_f, job->dv1_dx_f);
            px = xl + (LONG)(quads << 2u);
        }

        for (; px < xr; ++px) {
            if (interp_v0) {
                v0_col[0] = umd_clamp01(v0_cur_f[0]);
                v0_col[1] = umd_clamp01(v0_cur_f[1]);
                v0_col[2] = umd_clamp01(v0_cur_f[2]);
                v0_col[3] = umd_clamp01(v0_cur_f[3]);
                v0_cur_f[0] += job->dv0_dx_f[0];
                v0_cur_f[1] += job->dv0_dx_f[1];
                v0_cur_f[2] += job->dv0_dx_f[2];
                v0_cur_f[3] += job->dv0_dx_f[3];
            }
            if (interp_v1) {
                v1_col[0] = umd_clamp01(v1_cur_f[0]);
                v1_col[1] = umd_clamp01(v1_cur_f[1]);
                v1_col[2] = umd_clamp01(v1_cur_f[2]);
                v1_col[3] = umd_clamp01(v1_cur_f[3]);
                v1_cur_f[0] += job->dv1_dx_f[0];
                v1_cur_f[1] += job->dv1_dx_f[1];
                v1_cur_f[2] += job->dv1_dx_f[2];
                v1_cur_f[3] += job->dv1_dx_f[3];
            }
            umd_shade_pixel_fast(rc, st, dst_row, px, v0_col, v1_col, tc);
            for (UINT k = 0u; k < tc_step_cnt; ++k)
                tc[job->tc_step_idx[k]] += job->dtc_dx_f[k];
        }
    }
}

static VOID NTAPI umd_raster_tp_cb(PTP_CALLBACK_INSTANCE Instance, PVOID Context, PTP_WORK Work) {
    (void)Instance;
    (void)Work;
    G7_DEVICE *dev = (G7_DEVICE *)Context;
    if (!dev)
        return;
    G7_AFFINE_JOB *job = (G7_AFFINE_JOB *)dev->active_affine_job;
    if (!job)
        return;
    for (;;) {
        LONG y0 = InterlockedExchangeAdd(&job->next_y, job->strip);
        if (y0 >= job->max_y)
            break;
        LONG y1 = y0 + job->strip;
        if (y1 > job->max_y)
            y1 = job->max_y;
        umd_raster_affine_band(job, y0, y1);
    }
}

static void umd_raster_triangle_affine_2d(G7_DEVICE *dev,
                                          const G7_RASTER_CTX *rc, const G7_PIPELINE_STATE *st,
                                          const G7_SW_VERT *v0, const G7_SW_VERT *v1,
                                          const G7_SW_VERT *v2,
                                          LONG min_x, LONG max_x, LONG min_y, LONG max_y,
                                          BOOLEAN tl0, BOOLEAN tl1, BOOLEAN tl2,
                                          double inv_area, BOOLEAN flat) {
    double v0x = (double)v0->x, v0y = (double)v0->y;
    double v1x = (double)v1->x, v1y = (double)v1->y;
    double v2x = (double)v2->x, v2y = (double)v2->y;

    double de0_x = v1y - v2y, de0_y = v2x - v1x;
    double de1_x = v2y - v0y, de1_y = v0x - v2x;
    double de2_x = v0y - v1y, de2_y = v1x - v0x;

    double dw1_x = de1_x * inv_area;
    double dw2_x = de2_x * inv_area;

    G7_AFFINE_JOB job;
    job.rc = rc;
    job.st = st;
    job.v0 = v0;
    job.v1 = v1;
    job.v2 = v2;
    job.min_x = min_x;
    job.max_x = max_x;
    job.min_y = min_y;
    job.max_y = max_y;
    job.v0x = v0x;
    job.v2x = v2x;
    job.de1_x = de1_x;
    job.de2_x = de2_x;
    job.inv_area = inv_area;
    job.vx_e[0] = v1x; job.vx_e[1] = v2x; job.vx_e[2] = v0x;
    job.vy_e[0] = v1y; job.vy_e[1] = v2y; job.vy_e[2] = v0y;
    job.dx_e[0] = de0_x; job.dx_e[1] = de1_x; job.dx_e[2] = de2_x;
    job.dy_e[0] = de0_y; job.dy_e[1] = de1_y; job.dy_e[2] = de2_y;
    job.tl_e[0] = tl0; job.tl_e[1] = tl1; job.tl_e[2] = tl2;

    job.v0_col[0] = 1.0f; job.v0_col[1] = 1.0f; job.v0_col[2] = 1.0f; job.v0_col[3] = 1.0f;
    job.interp_v0 = FALSE;
    job.dv0_dx_f[0] = 0.0f; job.dv0_dx_f[1] = 0.0f; job.dv0_dx_f[2] = 0.0f; job.dv0_dx_f[3] = 0.0f;
    if (rc->ps_need_v0) {
        job.v0_col[0] = v0->r; job.v0_col[1] = v0->g; job.v0_col[2] = v0->b; job.v0_col[3] = v0->a;
        if (!flat && (v1->r != v0->r || v2->r != v0->r ||
                      v1->g != v0->g || v2->g != v0->g ||
                      v1->b != v0->b || v2->b != v0->b ||
                      v1->a != v0->a || v2->a != v0->a)) {
            job.interp_v0 = TRUE;
            job.dv0_dx_f[0] = (FLOAT)(((double)v1->r - (double)v0->r) * dw1_x + ((double)v2->r - (double)v0->r) * dw2_x);
            job.dv0_dx_f[1] = (FLOAT)(((double)v1->g - (double)v0->g) * dw1_x + ((double)v2->g - (double)v0->g) * dw2_x);
            job.dv0_dx_f[2] = (FLOAT)(((double)v1->b - (double)v0->b) * dw1_x + ((double)v2->b - (double)v0->b) * dw2_x);
            job.dv0_dx_f[3] = (FLOAT)(((double)v1->a - (double)v0->a) * dw1_x + ((double)v2->a - (double)v0->a) * dw2_x);
        }
    }

    job.fast_span_mode = G7_FAST_SPAN_NONE;
    job.fast_view = NULL;
    UINT fast_tc_base = 0u;
    job.fast_force_a = -1;
    job.solid_argb = 0u;
    job.fast_mr = 255u; job.fast_mg = 255u; job.fast_mb = 255u; job.fast_ma = 255u;
    job.fast_mul_scalar = FALSE;
    job.fast_u0 = 0.0; job.fast_du_w1 = 0.0; job.fast_du_w2 = 0.0; job.fast_du_dx = 0.0;
    job.fast_v0 = 0.0; job.fast_dv_w1 = 0.0; job.fast_dv_w2 = 0.0; job.fast_dv_dx = 0.0;

    if (rc->fast_write && rc->fast_blend < 3u) {
        const G7_SM2_PROGRAM *prog = &st->ps->program;
        const G7_SM2_INFO *pinfo = &prog->info;
        UINT8 kind = pinfo->ps_fast_kind;

        if (kind == G7_SM2_PS_FAST_TEX) {
            const G7_TEX_VIEW *view = &rc->tex[pinfo->ps_fast_sampler];
            if (view->fast_mode != 0u && view->subs) {
                job.fast_span_mode = G7_FAST_SPAN_TEX;
                job.fast_view = view;
                fast_tc_base = 4u * (UINT)pinfo->ps_fast_tc;
                job.fast_force_a = view->fast_xrgb ? 255 : -1;
            }
        } else if (kind == G7_SM2_PS_FAST_TEX_MUL_C ||
                   (kind == G7_SM2_PS_FAST_TEX_MUL_V0 && !job.interp_v0)) {
            const G7_TEX_VIEW *view = &rc->tex[pinfo->ps_fast_sampler];
            const FLOAT *mc = (kind == G7_SM2_PS_FAST_TEX_MUL_C)
                                  ? rc->ps_eff_consts[pinfo->ps_fast_const_reg]
                                  : job.v0_col;
            if (view->fast_mode != 0u && view->subs &&
                mc[0] >= 0.0f && mc[0] <= 1.0f && mc[1] >= 0.0f && mc[1] <= 1.0f &&
                mc[2] >= 0.0f && mc[2] <= 1.0f && mc[3] >= 0.0f && mc[3] <= 1.0f) {
                job.fast_view = view;
                fast_tc_base = 4u * (UINT)pinfo->ps_fast_tc;
                job.fast_mr = (UINT32)(mc[0] * 256.0f + 0.5f);
                job.fast_mg = (UINT32)(mc[1] * 256.0f + 0.5f);
                job.fast_mb = (UINT32)(mc[2] * 256.0f + 0.5f);
                job.fast_ma = (UINT32)(mc[3] * 256.0f + 0.5f);
                if (job.fast_mr == 256u && job.fast_mg == 256u &&
                    job.fast_mb == 256u && job.fast_ma == 256u) {
                    job.fast_span_mode = G7_FAST_SPAN_TEX;
                    job.fast_force_a = view->fast_xrgb ? 255 : -1;
                } else {
                    job.fast_span_mode = G7_FAST_SPAN_TEX_MUL;
                    job.fast_mul_scalar = (job.fast_mr == job.fast_mg &&
                                           job.fast_mg == job.fast_mb &&
                                           job.fast_mb == job.fast_ma) ? TRUE : FALSE;
                }
            }
        } else if (kind == G7_SM2_PS_FAST_SOLID_C) {
            const FLOAT *c = rc->ps_eff_consts[pinfo->ps_fast_const_reg];
            job.solid_argb = (umd_f_to_u8(c[3]) << 24u) | (umd_f_to_u8(c[0]) << 16u) |
                             (umd_f_to_u8(c[1]) <<  8u) |  umd_f_to_u8(c[2]);
            job.fast_span_mode = G7_FAST_SPAN_SOLID;
        } else if (kind == G7_SM2_PS_FAST_SOLID_V0 && !job.interp_v0) {
            job.solid_argb = (umd_f_to_u8(job.v0_col[3]) << 24u) |
                             (umd_f_to_u8(job.v0_col[0]) << 16u) |
                             (umd_f_to_u8(job.v0_col[1]) <<  8u) |
                              umd_f_to_u8(job.v0_col[2]);
            job.fast_span_mode = G7_FAST_SPAN_SOLID;
        } else if (kind == G7_SM2_PS_FAST_NONE && prog->insn_count == 3u &&
                   (pinfo->flags & (G7_SM2_FLAG_HAS_FLOW | G7_SM2_FLAG_HAS_TEXKILL |
                                    G7_SM2_FLAG_HAS_ODEPTH | G7_SM2_FLAG_HAS_TEXLDP |
                                    G7_SM2_FLAG_HAS_TEXLDB)) == 0u &&
                   pinfo->oc0_wmask == 0x0Fu) {
            /* Recognize dwmcore.dll opaque-window (texld; mov rK.a, cR.L; mov oC0, rK)
             * and opacity-fade (texld; mul rM, rK, cR.swz; mov oC0, rM) shaders. */
            const G7_SM2_INSN *i0 = &prog->insns[0];
            const G7_SM2_INSN *i1 = &prog->insns[1];
            const G7_SM2_INSN *i2 = &prog->insns[2];
            if (umd_sm2_insn_is_texld_2d(pinfo, i0) &&
                umd_sm2_dst_is_full_temp(i0->dst) &&
                (i0->dst.dst_mod & G7_SM2_DSTMOD_SAT) == 0u &&
                umd_sm2_insn_is_mov_temp_to_oc0(i2, i1->dst.reg_num)) {
                UINT8 rK = i0->dst.reg_num;
                const G7_TEX_VIEW *view = &rc->tex[i0->src[1].reg_num];
                if (view->fast_mode != 0u && view->subs) {
                    if (i1->op == (UINT8)G7_SM2_OP_MOV &&
                        i1->dst.reg_type == (UINT8)G7_SM2_REG_TEMP &&
                        i1->dst.reg_num == rK &&
                        i1->dst.write_mask == 0x08u &&
                        umd_sm2_dst_no_shift(i1->dst) &&
                        i1->src[0].reg_type == (UINT8)G7_SM2_REG_CONST &&
                        i1->src[0].reg_num < UMD_SM2_MAX_PS_CONSTS &&
                        i1->src[0].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                        UINT lane = G7_SM2_SWZ_LANE(i1->src[0].swizzle, 3u);
                        FLOAT fa = rc->ps_eff_consts[i1->src[0].reg_num][lane];
                        job.fast_span_mode = G7_FAST_SPAN_TEX;
                        job.fast_view = view;
                        fast_tc_base = 4u * (UINT)i0->src[0].reg_num;
                        job.fast_force_a = (INT)umd_f_to_u8(fa);
                    } else if (i1->op == (UINT8)G7_SM2_OP_MUL &&
                               umd_sm2_dst_is_full_temp(i1->dst)) {
                        const G7_SM2_SRC *cs = NULL;
                        if (i1->src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                            i1->src[0].reg_num == rK && umd_sm2_src_is_plain(i1->src[0]) &&
                            i1->src[1].reg_type == (UINT8)G7_SM2_REG_CONST &&
                            i1->src[1].reg_num < UMD_SM2_MAX_PS_CONSTS &&
                            i1->src[1].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                            cs = &i1->src[1];
                        } else if (i1->src[1].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                                   i1->src[1].reg_num == rK && umd_sm2_src_is_plain(i1->src[1]) &&
                                   i1->src[0].reg_type == (UINT8)G7_SM2_REG_CONST &&
                                   i1->src[0].reg_num < UMD_SM2_MAX_PS_CONSTS &&
                                   i1->src[0].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                            cs = &i1->src[0];
                        }
                        if (cs) {
                            const FLOAT *cr = rc->ps_eff_consts[cs->reg_num];
                            FLOAT c0 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 0u)];
                            FLOAT c1 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 1u)];
                            FLOAT c2 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 2u)];
                            FLOAT c3 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 3u)];
                            if (c0 >= 0.0f && c0 <= 1.0f && c1 >= 0.0f && c1 <= 1.0f &&
                                c2 >= 0.0f && c2 <= 1.0f && c3 >= 0.0f && c3 <= 1.0f) {
                                job.fast_view = view;
                                fast_tc_base = 4u * (UINT)i0->src[0].reg_num;
                                job.fast_mr = (UINT32)(c0 * 256.0f + 0.5f);
                                job.fast_mg = (UINT32)(c1 * 256.0f + 0.5f);
                                job.fast_mb = (UINT32)(c2 * 256.0f + 0.5f);
                                job.fast_ma = (UINT32)(c3 * 256.0f + 0.5f);
                                if (job.fast_mr == 256u && job.fast_mg == 256u &&
                                    job.fast_mb == 256u && job.fast_ma == 256u) {
                                    job.fast_span_mode = G7_FAST_SPAN_TEX;
                                    job.fast_force_a = view->fast_xrgb ? 255 : -1;
                                } else {
                                    job.fast_span_mode = G7_FAST_SPAN_TEX_MUL;
                                    job.fast_mul_scalar = (job.fast_mr == job.fast_mg &&
                                                           job.fast_mg == job.fast_mb &&
                                                           job.fast_mb == job.fast_ma) ? TRUE : FALSE;
                                }
                            }
                        }
                    }
                }
            }
        }

        if (job.fast_span_mode == G7_FAST_SPAN_TEX ||
            job.fast_span_mode == G7_FAST_SPAN_TEX_MUL) {
            job.fast_u0 = (double)v0->uv.c[fast_tc_base + 0u];
            job.fast_du_w1 = (double)v1->uv.c[fast_tc_base + 0u] - job.fast_u0;
            job.fast_du_w2 = (double)v2->uv.c[fast_tc_base + 0u] - job.fast_u0;
            job.fast_du_dx = job.fast_du_w1 * dw1_x + job.fast_du_w2 * dw2_x;
            job.fast_v0 = (double)v0->uv.c[fast_tc_base + 1u];
            job.fast_dv_w1 = (double)v1->uv.c[fast_tc_base + 1u] - job.fast_v0;
            job.fast_dv_w2 = (double)v2->uv.c[fast_tc_base + 1u] - job.fast_v0;
            job.fast_dv_dx = job.fast_dv_w1 * dw1_x + job.fast_dv_w2 * dw2_x;
        }
    }

    job.tc_step_cnt = 0u;
    job.v1_col[0] = 0.0f; job.v1_col[1] = 0.0f; job.v1_col[2] = 0.0f; job.v1_col[3] = 1.0f;
    job.interp_v1 = FALSE;
    job.dv1_dx_f[0] = 0.0f; job.dv1_dx_f[1] = 0.0f; job.dv1_dx_f[2] = 0.0f; job.dv1_dx_f[3] = 0.0f;
    job.can_batch4 = FALSE;
    job.batch4_zero_temps = 0u;

    if (job.fast_span_mode == G7_FAST_SPAN_NONE) {
        job.can_batch4 = umd_ps_can_batch4(rc, &st->ps->program, &job.batch4_zero_temps);
        UINT8 tc_mask = rc->tc_mask;
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            UINT base = 4u * i;
            if ((tc_mask & (1u << i)) != 0u) {
                for (UINT c = 0u; c < 4u; ++c) {
                    UINT j = base + c;
                    FLOAT a0 = v0->uv.c[j];
                    FLOAT a1 = v1->uv.c[j];
                    FLOAT a2 = v2->uv.c[j];
                    job.tc_init[j] = a0;
                    if (a1 != a0 || a2 != a0) {
                        job.tc_step_idx[job.tc_step_cnt] = (UINT8)j;
                        job.dtc_dx_f[job.tc_step_cnt] = (FLOAT)(((double)a1 - (double)a0) * dw1_x +
                                                                ((double)a2 - (double)a0) * dw2_x);
                        job.tc_step_cnt++;
                    }
                }
            } else {
                job.tc_init[base + 0u] = 0.0f;
                job.tc_init[base + 1u] = 0.0f;
                job.tc_init[base + 2u] = 0.0f;
                job.tc_init[base + 3u] = 1.0f;
            }
        }
        if (rc->need_specular) {
            job.v1_col[0] = v0->sr; job.v1_col[1] = v0->sg; job.v1_col[2] = v0->sb; job.v1_col[3] = v0->sa;
            if (!flat && (v1->sr != v0->sr || v2->sr != v0->sr ||
                          v1->sg != v0->sg || v2->sg != v0->sg ||
                          v1->sb != v0->sb || v2->sb != v0->sb ||
                          v1->sa != v0->sa || v2->sa != v0->sa)) {
                job.interp_v1 = TRUE;
                job.dv1_dx_f[0] = (FLOAT)(((double)v1->sr - (double)v0->sr) * dw1_x + ((double)v2->sr - (double)v0->sr) * dw2_x);
                job.dv1_dx_f[1] = (FLOAT)(((double)v1->sg - (double)v0->sg) * dw1_x + ((double)v2->sg - (double)v0->sg) * dw2_x);
                job.dv1_dx_f[2] = (FLOAT)(((double)v1->sb - (double)v0->sb) * dw1_x + ((double)v2->sb - (double)v0->sb) * dw2_x);
                job.dv1_dx_f[3] = (FLOAT)(((double)v1->sa - (double)v0->sa) * dw1_x + ((double)v2->sa - (double)v0->sa) * dw2_x);
            }
        }
    }

    LONG height = max_y - min_y;
    LONG width = max_x - min_x;
    BOOLEAN use_mt = (dev != NULL && dev->tp_work != NULL && dev->cpu_count > 1u &&
                      height >= 32 && (INT64)width * (INT64)height >= 65536) ? TRUE : FALSE;
    if (use_mt) {
        UINT sampled_mask = st->ps->program.info.ps_sampled_mask;
        const UINT8 *rt_lo = rc->rt_ptr;
        const UINT8 *rt_hi = rc->rt_ptr + (SIZE_T)rc->rt_height * (SIZE_T)rc->rt_pitch;
        for (UINT si = 0u; si < G7_TEXTURE_INPUTS; ++si) {
            if ((sampled_mask & (1u << si)) == 0u)
                continue;
            const G7_TEX_VIEW *tv = &rc->tex[si];
            if (tv->sub0.ptr) {
                const UINT8 *t_lo = tv->sub0.ptr;
                const UINT8 *t_hi = t_lo + (SIZE_T)tv->sub0.height * (SIZE_T)tv->sub0.pitch;
                if (t_lo < rt_hi && rt_lo < t_hi) {
                    use_mt = FALSE;
                    break;
                }
            }
            if (tv->subs && tv->subs != &tv->sub0) {
                for (UINT s = 0u; s < tv->surf_count; ++s) {
                    if (tv->subs[s].ptr == rc->rt_ptr) {
                        use_mt = FALSE;
                        break;
                    }
                }
                if (!use_mt)
                    break;
            }
        }
    }

    if (use_mt) {
        LONG strip = height / (LONG)(dev->cpu_count * 4u);
        if (strip < 16)
            strip = 16;
        UINT bands = (UINT)((height + strip - 1) / strip);
        UINT extra = (bands > 1u) ? (bands - 1u) : 0u;
        if (extra > dev->cpu_count - 1u)
            extra = dev->cpu_count - 1u;
        if (extra > 0u) {
            job.strip = strip;
            job.next_y = min_y;
            if (InterlockedCompareExchangePointer((PVOID volatile *)&dev->active_affine_job,
                                                  &job, NULL) == NULL) {
                for (UINT i = 0u; i < extra; ++i)
                    TpPostWork(dev->tp_work);
                for (;;) {
                    LONG y0 = InterlockedExchangeAdd(&job.next_y, job.strip);
                    if (y0 >= job.max_y)
                        break;
                    LONG y1 = y0 + job.strip;
                    if (y1 > job.max_y)
                        y1 = job.max_y;
                    umd_raster_affine_band(&job, y0, y1);
                }
                TpWaitForWork(dev->tp_work, FALSE);
                InterlockedExchangePointer((PVOID volatile *)&dev->active_affine_job, NULL);
                return;
            }
        }
    }

    umd_raster_affine_band(&job, min_y, max_y);
}
#endif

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
    UINT32 flat_spec = umd_pack_color(v0.sr, v0.sg, v0.sb, v0.sa);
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
    if (st->ps != NULL && rc->has_ps_eff_consts &&
        !rc->ps_need_derivs && !rc->use_z && !rc->use_stencil &&
        !st->rs[D3DDDIRS_FOGENABLE] &&
        v0.rhw == v1.rhw && v1.rhw == v2.rhw) {
        umd_raster_triangle_affine_2d(rc->dev, rc, st, &v0, &v1, &v2,
                                      min_x, max_x, min_y, max_y,
                                      tl0, tl1, tl2, inv_area, flat);
        return;
    }
    UINT8 tc_mask = rc->tc_mask;
    BOOLEAN interp_tc = (tc_mask != 0u) ? TRUE : FALSE;
    BOOLEAN persp = (v0.rhw > 0.0f && v1.rhw > 0.0f && v2.rhw > 0.0f) ? TRUE : FALSE;
    BOOLEAN need_deriv = (st->ps != NULL) ? rc->ps_need_derivs : rc->ff_need_derivs;
    double dw0_x = 0.0, dw0_y = 0.0, dw1_x = 0.0, dw1_y = 0.0, dw2_x = 0.0, dw2_y = 0.0;
    double dq_x = 0.0, dq_y = 0.0;
    double num_x[G7_UV_COMPONENTS], num_y[G7_UV_COMPONENTS];
    G7_TEX_DERIV tri_td;
    umd_zero(&tri_td, sizeof(tri_td));
    for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i)
        tri_td.uv.c[4u * i + 3u] = 1.0f;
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
        double r0 = persp ? v0.rhw : 1.0, r1 = persp ? v1.rhw : 1.0, r2 = persp ? v2.rhw : 1.0;
        dq_x = dw0_x * r0 + dw1_x * r1 + dw2_x * r2;
        dq_y = dw0_y * r0 + dw1_y * r1 + dw2_y * r2;
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            if ((tc_mask & (1u << i)) == 0u)
                continue;
            for (UINT c = 0u; c < 4u; ++c) {
                UINT j = 4u * i + c;
                double a0 = r0 * v0.uv.c[j], a1 = r1 * v1.uv.c[j], a2 = r2 * v2.uv.c[j];
                num_x[j] = dw0_x * a0 + dw1_x * a1 + dw2_x * a2;
                num_y[j] = dw0_y * a0 + dw1_y * a1 + dw2_y * a2;
                if (!persp) {
                    tri_td.dx.c[j] = (FLOAT)num_x[j];
                    tri_td.dy.c[j] = (FLOAT)num_y[j];
                }
            }
        }
        tri_td.valid = TRUE;
    }
    G7_TEX_DERIV px_td = tri_td;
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
            UINT32 spec = 0xFF000000u;
            if (rc->need_specular) {
                if (flat) {
                    spec = flat_spec;
                } else if (has_q) {
                    spec = umd_pack_color((FLOAT)((q0 * (double)v0.sr + q1 * (double)v1.sr + q2 * (double)v2.sr) * inv_q),
                                          (FLOAT)((q0 * (double)v0.sg + q1 * (double)v1.sg + q2 * (double)v2.sg) * inv_q),
                                          (FLOAT)((q0 * (double)v0.sb + q1 * (double)v1.sb + q2 * (double)v2.sb) * inv_q),
                                          (FLOAT)((q0 * (double)v0.sa + q1 * (double)v1.sa + q2 * (double)v2.sa) * inv_q));
                } else {
                    spec = umd_pack_color(w0 * v0.sr + w1 * v1.sr + w2 * v2.sr,
                                          w0 * v0.sg + w1 * v1.sg + w2 * v2.sg,
                                          w0 * v0.sb + w1 * v1.sb + w2 * v2.sb,
                                          w0 * v0.sa + w1 * v1.sa + w2 * v2.sa);
                }
            }
            if (interp_tc) {
                for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
                    if ((tc_mask & (1u << i)) == 0u)
                        continue;
                    for (UINT c = 0u; c < 4u; ++c) {
                        UINT j = 4u * i + c;
                        double a0 = v0.uv.c[j], a1 = v1.uv.c[j], a2 = v2.uv.c[j];
                        double value = has_q ? (q0 * a0 + q1 * a1 + q2 * a2) * inv_q :
                                               w0d * a0 + w1d * a1 + w2d * a2;
                        px_td.uv.c[j] = (FLOAT)value;
                        if (need_deriv && persp) {
                            if (has_q) {
                                px_td.dx.c[j] = (FLOAT)((num_x[j] - value * dq_x) * inv_q);
                                px_td.dy.c[j] = (FLOAT)((num_y[j] - value * dq_y) * inv_q);
                            } else {
                                px_td.dx.c[j] = 0.0f;
                                px_td.dy.c[j] = 0.0f;
                            }
                        }
                    }
                }
            }
            FLOAT z = (FLOAT)(w0d * (double)v0.z + w1d * (double)v1.z + w2d * (double)v2.z + z_bias);
            umd_write_pixel_full(rc, st, px, py, col, spec,
                                 w0 * v0.fog + w1 * v1.fog + w2 * v2.fog,
                                 z, is_ccw, interp_tc ? &px_td : NULL);
#else
            FLOAT u = 0.0f, v = 0.0f;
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
                    u = (q0 * v0.uv.c[0] + q1 * v1.uv.c[0] + q2 * v2.uv.c[0]) * inv_q;
                    v = (q0 * v0.uv.c[1] + q1 * v1.uv.c[1] + q2 * v2.uv.c[1]) * inv_q;
                } else {
                    u = w0 * v0.uv.c[0] + w1 * v1.uv.c[0] + w2 * v2.uv.c[0];
                    v = w0 * v0.uv.c[1] + w1 * v1.uv.c[1] + w2 * v2.uv.c[1];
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
    FLOAT sr, sg, sb, sa;
    FLOAT fog;
    G7_UV_SET uv;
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
    o.sr  = a->sr  + (b->sr  - a->sr)  * t;
    o.sg  = a->sg  + (b->sg  - a->sg)  * t;
    o.sb  = a->sb  + (b->sb  - a->sb)  * t;
    o.sa  = a->sa  + (b->sa  - a->sa)  * t;
    o.fog = a->fog + (b->fog - a->fog) * t;
    for (UINT i = 0u; i < G7_UV_COMPONENTS; ++i)
        o.uv.c[i] = a->uv.c[i] + (b->uv.c[i] - a->uv.c[i]) * t;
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
    /* Direct3D 9 viewport maps NDC [-1, +1] to [vp.x, vp.x + vp.w] without a
     * -0.5 shift (pixel centers are at integer screen coords, and d3d10level9
     * already injects its own -1/W, +1/H half-pixel shift into translated VS). */
    v->x = vp->x + (ndc_x + 1.0f) * (0.5f * vp->w);
    v->y = vp->y + (1.0f - ndc_y) * (0.5f * vp->h);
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
    out->sr = c->sr;
    out->sg = c->sg;
    out->sb = c->sb;
    out->sa = c->sa;
    out->uv = c->uv;
    out->fog = c->fog;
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
                            v_in[0].sr, v_in[0].sg, v_in[0].sb, v_in[0].sa,
                            v_in[0].fog, v_in[0].uv };
        G7_CLIP_VERT c1 = { v_in[1].clip_x, v_in[1].clip_y, v_in[1].clip_z, v_in[1].clip_w,
                            v_in[1].r, v_in[1].g, v_in[1].b, v_in[1].a,
                            v_in[1].sr, v_in[1].sg, v_in[1].sb, v_in[1].sa,
                            v_in[1].fog, v_in[1].uv };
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
    G7_CLIP_VERT *buf = (G7_CLIP_VERT *)umd_alloc(20u * sizeof(*buf));
    if (!buf)
        return;
    G7_CLIP_VERT *src = buf;
    G7_CLIP_VERT *dst = buf + 10u;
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
        src[i].sr = v_in[i].sr;
        src[i].sg = v_in[i].sg;
        src[i].sb = v_in[i].sb;
        src[i].sa = v_in[i].sa;
        src[i].uv = v_in[i].uv;
        src[i].fog = v_in[i].fog;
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

    if (count < 3u) {
        umd_free(buf);
        return;
    }

    G7_SW_VERT v0;
    umd_clip_vert_to_sw(&src[0], &v0);
    if (!umd_viewport_transform(vp, &v0)) {
        umd_free(buf);
        return;
    }

    for (UINT i = 1u; i + 1u < count; i++) {
        G7_SW_VERT v1, v2;
        umd_clip_vert_to_sw(&src[i], &v1);
        umd_clip_vert_to_sw(&src[i + 1u], &v2);
        if (umd_viewport_transform(vp, &v1) && umd_viewport_transform(vp, &v2))
            umd_raster_triangle(rc, st, v0, v1, v2);
    }
    umd_free(buf);
}

static BOOLEAN umd_tri_offload_uv_const(const G7_PIPELINE_STATE *st, const G7_SW_VERT v[3]) {
    if (st->ps) {
        for (UINT i = 1u; i < 3u; ++i) {
            for (UINT j = 2u * G7_TEXTURE_INPUTS; j < G7_UV_COMPONENTS; ++j) {
                if (v[i].uv.c[j] != v[0].uv.c[j])
                    return FALSE;
            }
        }
    }
    return TRUE;
}

/* ---- GPU Accel2D Quad2D & Blur8 Offload (G7_LAB_PS20) ------------------- */

#define G7_BLUR_SYM_CONST 0u
#define G7_BLUR_SYM_COORD 1u
#define G7_BLUR_SYM_COLOR 2u

typedef struct {
    UINT8 kind;
    UINT8 tc_reg;
    UINT8 tc_lane;
    UINT8 color_ch;
    FLOAT k_val;
    FLOAT w[8];
} G7_BLUR_SYM_LANE;

typedef struct {
    UINT8 tc_u, lane_u;
    UINT8 tc_v, lane_v;
    FLOAT off_u, off_v;
} G7_BLUR_TAP_SRC;

typedef struct {
    UINT32          tap_count;
    G7_BLUR_TAP_SRC taps[8];
    FLOAT           tap_weight[8][4];
    FLOAT           const_add[4];
} G7_BLUR_PLAN;

typedef struct {
    G7_BLUR_SYM_LANE r[UMD_SM2_MAX_TEMPS][4];
    G7_BLUR_SYM_LANE oc0[4];
    G7_BLUR_PLAN     blur_plan;
    FLOAT            eff_consts[UMD_SM2_MAX_PS_CONSTS][4];
    G7_SW_VERT       quad_v[6];
} G7_ACCEL2D_WORK;

static INT umd_ceil_to_int(FLOAT x) {
    INT i = (INT)x;
    return ((FLOAT)i < x) ? (i + 1) : i;
}

static FLOAT umd_abs_f(FLOAT x) {
    return (x < 0.0f) ? -x : x;
}

static void umd_blur_make_const(G7_BLUR_SYM_LANE *dst, FLOAT v) {
    dst->kind = G7_BLUR_SYM_CONST;
    dst->tc_reg = 0u;
    dst->tc_lane = 0u;
    dst->color_ch = 0u;
    dst->k_val = v;
    for (UINT t = 0u; t < 8u; ++t)
        dst->w[t] = 0.0f;
}

static BOOLEAN umd_blur_read_src(const G7_ACCEL2D_WORK *wk,
                                 const FLOAT eff_consts[UMD_SM2_MAX_PS_CONSTS][4],
                                 const FLOAT *const_v0,
                                 G7_SM2_SRC src,
                                 G7_BLUR_SYM_LANE out[4]) {
    G7_BLUR_SYM_LANE raw[4];
    if (src.reg_type == (UINT8)G7_SM2_REG_TEMP) {
        if (src.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        for (UINT c = 0u; c < 4u; ++c)
            raw[c] = wk->r[src.reg_num][c];
    } else if (src.reg_type == (UINT8)G7_SM2_REG_CONST) {
        if (src.reg_num >= UMD_SM2_MAX_PS_CONSTS)
            return FALSE;
        for (UINT c = 0u; c < 4u; ++c)
            umd_blur_make_const(&raw[c], eff_consts[src.reg_num][c]);
    } else if (src.reg_type == (UINT8)G7_SM2_REG_TEXTURE) {
        if (src.reg_num >= G7_TEXTURE_INPUTS)
            return FALSE;
        for (UINT c = 0u; c < 4u; ++c) {
            umd_blur_make_const(&raw[c], 0.0f);
            raw[c].kind = G7_BLUR_SYM_COORD;
            raw[c].tc_reg = src.reg_num;
            raw[c].tc_lane = (UINT8)c;
        }
    } else if (src.reg_type == (UINT8)G7_SM2_REG_INPUT && src.reg_num == 0u && const_v0) {
        for (UINT c = 0u; c < 4u; ++c)
            umd_blur_make_const(&raw[c], const_v0[c]);
    } else {
        return FALSE;
    }

    for (UINT c = 0u; c < 4u; ++c) {
        UINT lane = G7_SM2_SWZ_LANE(src.swizzle, c);
        G7_BLUR_SYM_LANE v = raw[lane];
        if (src.src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
            /* keep */
        } else if (src.src_mod == (UINT8)G7_SM2_SRCMOD_NEG) {
            if (v.kind == G7_BLUR_SYM_COORD)
                return FALSE;
            v.k_val = -v.k_val;
            if (v.kind == G7_BLUR_SYM_COLOR) {
                for (UINT t = 0u; t < 8u; ++t)
                    v.w[t] = -v.w[t];
            }
        } else if (src.src_mod == (UINT8)G7_SM2_SRCMOD_COMP) {
            if (v.kind == G7_BLUR_SYM_COORD)
                return FALSE;
            v.k_val = 1.0f - v.k_val;
            if (v.kind == G7_BLUR_SYM_COLOR) {
                for (UINT t = 0u; t < 8u; ++t)
                    v.w[t] = -v.w[t];
            }
        } else {
            return FALSE;
        }
        out[c] = v;
    }
    return TRUE;
}

static BOOLEAN umd_blur_add_lane(const G7_BLUR_SYM_LANE *a, const G7_BLUR_SYM_LANE *b,
                                 FLOAT sign_b, G7_BLUR_SYM_LANE *out) {
    if (a->kind == G7_BLUR_SYM_CONST && b->kind == G7_BLUR_SYM_CONST) {
        umd_blur_make_const(out, a->k_val + sign_b * b->k_val);
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_COORD && b->kind == G7_BLUR_SYM_CONST) {
        *out = *a;
        out->k_val = a->k_val + sign_b * b->k_val;
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_CONST && b->kind == G7_BLUR_SYM_COORD && sign_b > 0.0f) {
        *out = *b;
        out->k_val = a->k_val + b->k_val;
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_COLOR && b->kind == G7_BLUR_SYM_CONST) {
        *out = *a;
        out->k_val = a->k_val + sign_b * b->k_val;
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_CONST && b->kind == G7_BLUR_SYM_COLOR) {
        *out = *b;
        out->k_val = a->k_val + sign_b * b->k_val;
        for (UINT t = 0u; t < 8u; ++t)
            out->w[t] = sign_b * b->w[t];
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_COLOR && b->kind == G7_BLUR_SYM_COLOR &&
        a->color_ch == b->color_ch) {
        *out = *a;
        out->k_val = a->k_val + sign_b * b->k_val;
        for (UINT t = 0u; t < 8u; ++t)
            out->w[t] = a->w[t] + sign_b * b->w[t];
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN umd_blur_mul_lane(const G7_BLUR_SYM_LANE *a, const G7_BLUR_SYM_LANE *b,
                                 G7_BLUR_SYM_LANE *out) {
    if (a->kind == G7_BLUR_SYM_CONST && b->kind == G7_BLUR_SYM_CONST) {
        umd_blur_make_const(out, a->k_val * b->k_val);
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_COLOR && b->kind == G7_BLUR_SYM_CONST) {
        FLOAT s = b->k_val;
        *out = *a;
        out->k_val = a->k_val * s;
        for (UINT t = 0u; t < 8u; ++t)
            out->w[t] = a->w[t] * s;
        return TRUE;
    }
    if (a->kind == G7_BLUR_SYM_CONST && b->kind == G7_BLUR_SYM_COLOR) {
        FLOAT s = a->k_val;
        *out = *b;
        out->k_val = b->k_val * s;
        for (UINT t = 0u; t < 8u; ++t)
            out->w[t] = b->w[t] * s;
        return TRUE;
    }
    return FALSE;
}

static __declspec(noinline) BOOLEAN
umd_accel2d_analyze_blur8(const G7_SM2_PROGRAM *prog,
                          const FLOAT eff_consts[UMD_SM2_MAX_PS_CONSTS][4],
                          const FLOAT *const_v0,
                          G7_ACCEL2D_WORK *wk) {
    for (UINT k = 0u; k < UMD_SM2_MAX_TEMPS; ++k) {
        for (UINT c = 0u; c < 4u; ++c)
            umd_blur_make_const(&wk->r[k][c], 0.0f);
    }
    for (UINT c = 0u; c < 4u; ++c)
        umd_blur_make_const(&wk->oc0[c], 0.0f);

    G7_BLUR_PLAN *plan = &wk->blur_plan;
    umd_zero(plan, sizeof(*plan));
    UINT8 oc0_written = 0u;

    for (UINT i = 0u; i < prog->insn_count; ++i) {
        const G7_SM2_INSN *in = &prog->insns[i];
        UINT8 op = in->op;
        if (op == (UINT8)G7_SM2_OP_NOP)
            continue;

        G7_BLUR_SYM_LANE s0[4], s1[4], s2[4], res[4];
        if (!umd_blur_read_src(wk, eff_consts, const_v0, in->src[0], s0))
            return FALSE;

        if (op == (UINT8)G7_SM2_OP_TEXLD) {
            if (plan->tap_count >= 8u ||
                s0[0].kind != G7_BLUR_SYM_COORD || s0[1].kind != G7_BLUR_SYM_COORD)
                return FALSE;
            UINT32 t = plan->tap_count++;
            plan->taps[t].tc_u = s0[0].tc_reg;
            plan->taps[t].lane_u = s0[0].tc_lane;
            plan->taps[t].off_u = s0[0].k_val;
            plan->taps[t].tc_v = s0[1].tc_reg;
            plan->taps[t].lane_v = s0[1].tc_lane;
            plan->taps[t].off_v = s0[1].k_val;
            for (UINT c = 0u; c < 4u; ++c) {
                umd_blur_make_const(&res[c], 0.0f);
                res[c].kind = G7_BLUR_SYM_COLOR;
                res[c].color_ch = (UINT8)c;
                res[c].w[t] = 1.0f;
            }
        } else {
            if (in->src_count >= 2u && !umd_blur_read_src(wk, eff_consts, const_v0, in->src[1], s1))
                return FALSE;
            if (in->src_count >= 3u && !umd_blur_read_src(wk, eff_consts, const_v0, in->src[2], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; ++c) {
                if ((in->dst.write_mask & (1u << c)) == 0u)
                    continue;
                if (op == (UINT8)G7_SM2_OP_MOV) {
                    res[c] = s0[c];
                } else if (op == (UINT8)G7_SM2_OP_ADD) {
                    if (!umd_blur_add_lane(&s0[c], &s1[c], 1.0f, &res[c]))
                        return FALSE;
                } else if (op == (UINT8)G7_SM2_OP_SUB) {
                    if (!umd_blur_add_lane(&s0[c], &s1[c], -1.0f, &res[c]))
                        return FALSE;
                } else if (op == (UINT8)G7_SM2_OP_MUL) {
                    if (!umd_blur_mul_lane(&s0[c], &s1[c], &res[c]))
                        return FALSE;
                } else if (op == (UINT8)G7_SM2_OP_MAD) {
                    G7_BLUR_SYM_LANE prod;
                    if (!umd_blur_mul_lane(&s0[c], &s1[c], &prod) ||
                        !umd_blur_add_lane(&prod, &s2[c], 1.0f, &res[c]))
                        return FALSE;
                } else if (op == (UINT8)G7_SM2_OP_LRP) {
                    G7_BLUR_SYM_LANE diff, scaled;
                    if (s0[c].kind != G7_BLUR_SYM_CONST ||
                        !umd_blur_add_lane(&s1[c], &s2[c], -1.0f, &diff) ||
                        !umd_blur_mul_lane(&s0[c], &diff, &scaled) ||
                        !umd_blur_add_lane(&scaled, &s2[c], 1.0f, &res[c]))
                        return FALSE;
                } else {
                    return FALSE;
                }
            }
        }

        BOOLEAN is_sat = ((in->dst.dst_mod & G7_SM2_DSTMOD_SAT) != 0u) ? TRUE : FALSE;
        G7_BLUR_SYM_LANE *dst_reg = (in->dst.reg_type == (UINT8)G7_SM2_REG_COLOROUT)
                                        ? wk->oc0
                                        : wk->r[in->dst.reg_num];
        for (UINT c = 0u; c < 4u; ++c) {
            if ((in->dst.write_mask & (1u << c)) == 0u)
                continue;
            if (is_sat) {
                if (res[c].kind == G7_BLUR_SYM_CONST) {
                    res[c].k_val = umd_clamp01(res[c].k_val);
                } else if (in->dst.reg_type != (UINT8)G7_SM2_REG_COLOROUT) {
                    return FALSE;
                }
            }
            dst_reg[c] = res[c];
        }
        if (in->dst.reg_type == (UINT8)G7_SM2_REG_COLOROUT)
            oc0_written |= in->dst.write_mask;
    }

    if (oc0_written != 0x0Fu || plan->tap_count < 2u || plan->tap_count > 8u)
        return FALSE;

    for (UINT c = 0u; c < 4u; ++c) {
        const G7_BLUR_SYM_LANE *ol = &wk->oc0[c];
        if (ol->kind == G7_BLUR_SYM_CONST) {
            if (!umd_is_finite_f(ol->k_val))
                return FALSE;
            plan->const_add[c] = ol->k_val;
            for (UINT t = 0u; t < 8u; ++t)
                plan->tap_weight[t][c] = 0.0f;
        } else if (ol->kind == G7_BLUR_SYM_COLOR && ol->color_ch == (UINT8)c) {
            if (!umd_is_finite_f(ol->k_val))
                return FALSE;
            plan->const_add[c] = ol->k_val;
            for (UINT t = 0u; t < 8u; ++t) {
                FLOAT wt = (t < plan->tap_count) ? ol->w[t] : 0.0f;
                if (!umd_is_finite_f(wt))
                    return FALSE;
                plan->tap_weight[t][c] = wt;
            }
        } else {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN umd_accel2d_tri_cull_ok(const G7_SW_VERT v[3], UINT cull) {
    double area2 = ((double)v[1].x - (double)v[0].x) * ((double)v[2].y - (double)v[0].y) -
                   ((double)v[1].y - (double)v[0].y) * ((double)v[2].x - (double)v[0].x);
    if (area2 == 0.0)
        return FALSE;
    if (cull == D3DCULL_CW && area2 > 0.0)
        return FALSE;
    if (cull == D3DCULL_CCW && area2 < 0.0)
        return FALSE;
    return TRUE;
}

/* Detect whether two unculled screen-space triangles form an exact axis-aligned
 * rectangle with 4 corners TL, TR, BL, BR. Returns TRUE and writes corners[0..3]. */
static BOOLEAN umd_accel2d_detect_rect(const G7_SW_VERT t0[3], const G7_SW_VERT t1[3],
                                       G7_SW_VERT corners[4]) {
    FLOAT rx0 = t0[0].x, rx1 = t0[0].x;
    FLOAT ry0 = t0[0].y, ry1 = t0[0].y;
    for (UINT i = 0u; i < 3u; ++i) {
        if (t0[i].x < rx0) rx0 = t0[i].x;
        if (t0[i].x > rx1) rx1 = t0[i].x;
        if (t0[i].y < ry0) ry0 = t0[i].y;
        if (t0[i].y > ry1) ry1 = t0[i].y;
        if (t1[i].x < rx0) rx0 = t1[i].x;
        if (t1[i].x > rx1) rx1 = t1[i].x;
        if (t1[i].y < ry0) ry0 = t1[i].y;
        if (t1[i].y > ry1) ry1 = t1[i].y;
    }
    if (!(rx1 > rx0 && ry1 > ry0))
        return FALSE;

    UINT mask0 = 0u, mask1 = 0u;
    BOOLEAN have[4] = { FALSE, FALSE, FALSE, FALSE };
    for (UINT pass = 0u; pass < 2u; ++pass) {
        const G7_SW_VERT *tri = (pass == 0u) ? t0 : t1;
        UINT m = 0u;
        for (UINT i = 0u; i < 3u; ++i) {
            UINT cx, cy;
            if (tri[i].x == rx0) cx = 0u;
            else if (tri[i].x == rx1) cx = 1u;
            else return FALSE;
            if (tri[i].y == ry0) cy = 0u;
            else if (tri[i].y == ry1) cy = 1u;
            else return FALSE;
            UINT cid = (cy << 1u) | cx; /* 0=TL, 1=TR, 2=BL, 3=BR */
            m |= (1u << cid);
            if (!have[cid]) {
                corners[cid] = tri[i];
                have[cid] = TRUE;
            } else {
                /* Shared diagonal vertices must agree on texcoords and color. */
                if (umd_abs_f(corners[cid].r - tri[i].r) > 1e-4f ||
                    umd_abs_f(corners[cid].g - tri[i].g) > 1e-4f ||
                    umd_abs_f(corners[cid].b - tri[i].b) > 1e-4f ||
                    umd_abs_f(corners[cid].a - tri[i].a) > 1e-4f)
                    return FALSE;
                for (UINT j = 0u; j < G7_UV_COMPONENTS; ++j) {
                    if (umd_abs_f(corners[cid].uv.c[j] - tri[i].uv.c[j]) > 1e-4f)
                        return FALSE;
                }
            }
        }
        if (pass == 0u) mask0 = m;
        else mask1 = m;
    }

    if ((mask0 | mask1) != 0x0Fu)
        return FALSE;
    UINT shared = mask0 & mask1;
    if (shared != 0x09u && shared != 0x06u) /* TL+BR or TR+BL diagonal */
        return FALSE;
    /* Each triangle must have 3 distinct corners. */
    if ((mask0 & (mask0 - 1u)) == 0u || (mask1 & (mask1 - 1u)) == 0u)
        return FALSE;
    UINT only0 = mask0 & ~shared;
    UINT only1 = mask1 & ~shared;
    if (only0 == 0u || (only0 & (only0 - 1u)) != 0u ||
        only1 == 0u || (only1 & (only1 - 1u)) != 0u)
        return FALSE;
    return TRUE;
}

typedef struct {
    UINT8         kind; /* 0=QUAD2D, 1=BLUR8 */
    UINT8         quad_mode;
    UINT8         filter;
    UINT8         addr_u;
    UINT8         addr_v;
    UINT8         blend;
    UINT8         tc_idx;
    UINT8         sampler_idx;
    BOOLEAN       need_const_v0;
    BOOLEAN       src_is_xrgb;
    BOOLEAN       dst_is_xrgb;
    D3DKMT_HANDLE src_alloc;
    D3DKMT_HANDLE dst_alloc;
    UINT32        solid_argb;
    UINT32        border_argb;
    UINT16        mul_rgba[4];
    INT32         force_a;
    RECT          clip;
} G7_A2D_DRAW_PLAN;

static BOOLEAN umd_accel2d_check_tex(const G7_PIPELINE_STATE *st, UINT sampler_idx,
                                     BOOLEAN require_linear,
                                     D3DKMT_HANDLE *out_alloc, BOOLEAN *out_xrgb,
                                     UINT8 *out_filter, UINT8 *out_au, UINT8 *out_av,
                                     UINT32 *out_border) {
    if (sampler_idx >= G7_TEXTURE_INPUTS)
        return FALSE;
    G7_RESOURCE *tex = st->textures[sampler_idx];
    if (!tex || tex->surf_count != 1u || tex->mip_levels > 1u ||
        tex->is_cubemap || tex->is_volume || tex->is_depth_stencil || tex->is_linear_buffer ||
        !tex->subs[0].has_km_alloc || tex->subs[0].app_locked ||
        !umd_is_color32_format(tex->format) ||
        tex->subs[0].byte_size > G7_2D_SCRATCH_BYTES ||
        st->tss[sampler_idx][D3DDDITSS_SRGBTEXTURE] != 0u)
        return FALSE;

    UINT minf = st->tss[sampler_idx][D3DDDITSS_MINFILTER];
    UINT magf = st->tss[sampler_idx][D3DDDITSS_MAGFILTER];
    UINT au = st->tss[sampler_idx][D3DDDITSS_ADDRESSU];
    UINT av = st->tss[sampler_idx][D3DDDITSS_ADDRESSV];
    UINT eff_min = (minf == D3DDDITEXF_LINEAR) ? 2u :
                   (minf == D3DDDITEXF_ANISOTROPIC ? 3u : 1u);
    UINT eff_mag = (magf == D3DDDITEXF_LINEAR) ? 2u :
                   (magf == D3DDDITEXF_ANISOTROPIC ? 3u : 1u);
    if (eff_min != eff_mag || (eff_min != 1u && eff_min != 2u))
        return FALSE;
    if (require_linear && eff_min != 2u)
        return FALSE;
    if ((au != D3DTADDRESS_CLAMP && au != D3DTADDRESS_WRAP) ||
        (av != D3DTADDRESS_CLAMP && av != D3DTADDRESS_WRAP))
        return FALSE;

    *out_alloc = tex->subs[0].hAllocation;
    *out_xrgb = (tex->format == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE;
    *out_filter = (eff_min == 2u) ? G7_2D_FILTER_LINEAR : G7_2D_FILTER_POINT;
    *out_au = (au == D3DTADDRESS_WRAP) ? G7_2D_ADDR_WRAP : G7_2D_ADDR_CLAMP;
    *out_av = (av == D3DTADDRESS_WRAP) ? G7_2D_ADDR_WRAP : G7_2D_ADDR_CLAMP;
    *out_border = st->tss[sampler_idx][D3DDDITSS_BORDERCOLOR];
    return TRUE;
}

static BOOLEAN umd_accel2d_fetch_tri(const G7_PIPELINE_STATE *st, const G7_VLAYOUT *vl,
                                     D3DPRIMITIVETYPE prim_type, UINT p,
                                     INT64 base_stream0_bytes,
                                     BOOLEAN indexed, const VOID *idx_ptr, UINT idx_stride,
                                     UINT start_idx_bytes,
                                     INT64 non_indexed_start_vert, INT64 base_vertex,
                                     const G7_VIEWPORT *vp,
                                     G7_SW_VERT out_v[3],
                                     BOOLEAN *out_skip,
                                     BOOLEAN *out_need_clip) {
    *out_skip = FALSE;
    *out_need_clip = FALSE;
    UINT local_idx[3];
    if (prim_type == D3DPT_TRIANGLELIST) {
        local_idx[0] = p * 3u;
        local_idx[1] = p * 3u + 1u;
        local_idx[2] = p * 3u + 2u;
    } else if (prim_type == D3DPT_TRIANGLESTRIP) {
        if ((p & 1u) == 0u) {
            local_idx[0] = p;
            local_idx[1] = p + 1u;
            local_idx[2] = p + 2u;
        } else {
            local_idx[0] = p + 1u;
            local_idx[1] = p;
            local_idx[2] = p + 2u;
        }
    } else {
        local_idx[0] = 0u;
        local_idx[1] = p + 1u;
        local_idx[2] = p + 2u;
    }

    for (UINT k = 0u; k < 3u; ++k) {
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
        if (!umd_fetch_vertex(st, vl, base_stream0_bytes, vi, &out_v[k]))
            return FALSE;
    }

    if (vl->is_clip_space) {
        UINT oc0 = umd_clip_outcode(out_v[0].clip_x, out_v[0].clip_y, out_v[0].clip_z, out_v[0].clip_w);
        UINT oc1 = umd_clip_outcode(out_v[1].clip_x, out_v[1].clip_y, out_v[1].clip_z, out_v[1].clip_w);
        UINT oc2 = umd_clip_outcode(out_v[2].clip_x, out_v[2].clip_y, out_v[2].clip_z, out_v[2].clip_w);
        if (((oc0 | oc1 | oc2) & 0x80u) != 0u) {
            *out_skip = TRUE;
            return TRUE;
        }
        if (st->rs[D3DDDIRS_CLIPPING] && (oc0 & oc1 & oc2) != 0u) {
            *out_skip = TRUE;
            return TRUE;
        }
        /* Pure X/Y outcodes with constant positive clip_w need no geometry split:
         * viewport_transform + clip_rect produces identical affine coverage. */
        BOOLEAN constant_pos_w = (out_v[0].clip_w > 1e-30f &&
                                  out_v[0].clip_w == out_v[1].clip_w &&
                                  out_v[1].clip_w == out_v[2].clip_w) ? TRUE : FALSE;
        UINT nf_mask = (oc0 | oc1 | oc2) & 0x43u; /* near, far, w <= 0 */
        if (!st->rs[D3DDDIRS_CLIPPING] || (oc0 | oc1 | oc2) == 0u ||
            (constant_pos_w && nf_mask == 0u)) {
            if (!umd_viewport_transform(vp, &out_v[0]) ||
                !umd_viewport_transform(vp, &out_v[1]) ||
                !umd_viewport_transform(vp, &out_v[2])) {
                *out_skip = TRUE;
                return TRUE;
            }
        } else {
            *out_need_clip = TRUE;
            return TRUE;
        }
    }

    if (!umd_is_finite_f(out_v[0].x) || !umd_is_finite_f(out_v[0].y) ||
        !umd_is_finite_f(out_v[1].x) || !umd_is_finite_f(out_v[1].y) ||
        !umd_is_finite_f(out_v[2].x) || !umd_is_finite_f(out_v[2].y)) {
        *out_skip = TRUE;
        return TRUE;
    }
    return TRUE;
}

static BOOLEAN umd_accel2d_tri_affine_ok(const G7_SW_VERT v[3], const G7_A2D_DRAW_PLAN *plan,
                                         BOOLEAN flat) {
    if (!(v[0].rhw == v[1].rhw && v[1].rhw == v[2].rhw))
        return FALSE;
    if (plan->quad_mode != G7_2D_QUAD_MODE_SOLID || plan->kind == 1u) {
        UINT base = 4u * (UINT)plan->tc_idx;
        if (!umd_is_finite_f(v[0].uv.c[base]) || !umd_is_finite_f(v[0].uv.c[base + 1u]) ||
            !umd_is_finite_f(v[1].uv.c[base]) || !umd_is_finite_f(v[1].uv.c[base + 1u]) ||
            !umd_is_finite_f(v[2].uv.c[base]) || !umd_is_finite_f(v[2].uv.c[base + 1u]))
            return FALSE;
    }
    if (plan->need_const_v0) {
        if (!flat && (v[1].r != v[0].r || v[2].r != v[0].r ||
                      v[1].g != v[0].g || v[2].g != v[0].g ||
                      v[1].b != v[0].b || v[2].b != v[0].b ||
                      v[1].a != v[0].a || v[2].a != v[0].a))
            return FALSE;
        if (plan->quad_mode == G7_2D_QUAD_MODE_TEX_MUL) {
            if (!(v[0].r >= 0.0f && v[0].r <= 1.0f && v[0].g >= 0.0f && v[0].g <= 1.0f &&
                  v[0].b >= 0.0f && v[0].b <= 1.0f && v[0].a >= 0.0f && v[0].a <= 1.0f))
                return FALSE;
        }
    }
    return TRUE;
}

static HRESULT umd_accel2d_emit_quad_tri(G7_DEVICE *dev, const G7_A2D_DRAW_PLAN *plan,
                                         const G7_SW_VERT *v0, const G7_SW_VERT *v1,
                                         const G7_SW_VERT *v2, BOOLEAN is_rect) {
    G7_RENDER_CMD_QUAD2D cmd;
    umd_zero(&cmd, sizeof(cmd));
    cmd.hdr.opcode = G7_RENDER_OP_QUAD2D;
    cmd.hdr.size_bytes = sizeof(cmd);
    cmd.hdr.flags = (is_rect ? G7_2D_QUAD_IS_RECT : 0u) |
                    (plan->src_is_xrgb ? G7_2D_QUAD_SRC_XRGB : 0u) |
                    (plan->dst_is_xrgb ? G7_2D_QUAD_DST_XRGB : 0u);
    cmd.clip_rect.left = (INT32)plan->clip.left;
    cmd.clip_rect.top = (INT32)plan->clip.top;
    cmd.clip_rect.right = (INT32)plan->clip.right;
    cmd.clip_rect.bottom = (INT32)plan->clip.bottom;

    UINT tb = 4u * (UINT)plan->tc_idx;
    cmd.v0_bits[0] = g7_2d_f32_to_bits(v0->x);
    cmd.v0_bits[1] = g7_2d_f32_to_bits(v0->y);
    cmd.v1_bits[0] = g7_2d_f32_to_bits(v1->x);
    cmd.v1_bits[1] = g7_2d_f32_to_bits(v1->y);
    cmd.v2_bits[0] = g7_2d_f32_to_bits(v2->x);
    cmd.v2_bits[1] = g7_2d_f32_to_bits(v2->y);

    UINT8 eff_mode = plan->quad_mode;
    if (eff_mode != G7_2D_QUAD_MODE_SOLID) {
        cmd.v0_bits[2] = g7_2d_f32_to_bits(v0->uv.c[tb + 0u]);
        cmd.v0_bits[3] = g7_2d_f32_to_bits(v0->uv.c[tb + 1u]);
        cmd.v1_bits[2] = g7_2d_f32_to_bits(v1->uv.c[tb + 0u]);
        cmd.v1_bits[3] = g7_2d_f32_to_bits(v1->uv.c[tb + 1u]);
        cmd.v2_bits[2] = g7_2d_f32_to_bits(v2->uv.c[tb + 0u]);
        cmd.v2_bits[3] = g7_2d_f32_to_bits(v2->uv.c[tb + 1u]);
    }

    cmd.const_argb = plan->solid_argb;
    cmd.border_argb = plan->border_argb;
    cmd.mul_rgba[0] = plan->mul_rgba[0];
    cmd.mul_rgba[1] = plan->mul_rgba[1];
    cmd.mul_rgba[2] = plan->mul_rgba[2];
    cmd.mul_rgba[3] = plan->mul_rgba[3];
    cmd.force_a = plan->force_a;

    if (plan->need_const_v0) {
        if (eff_mode == G7_2D_QUAD_MODE_SOLID) {
            cmd.const_argb = umd_pack_color(v0->r, v0->g, v0->b, v0->a);
        } else if (eff_mode == G7_2D_QUAD_MODE_TEX_MUL) {
            UINT16 mr = (UINT16)(v0->r * 256.0f + 0.5f);
            UINT16 mg = (UINT16)(v0->g * 256.0f + 0.5f);
            UINT16 mb = (UINT16)(v0->b * 256.0f + 0.5f);
            UINT16 ma = (UINT16)(v0->a * 256.0f + 0.5f);
            if (mr == 256u && mg == 256u && mb == 256u && ma == 256u) {
                eff_mode = G7_2D_QUAD_MODE_TEX;
            }
            cmd.mul_rgba[0] = mr;
            cmd.mul_rgba[1] = mg;
            cmd.mul_rgba[2] = mb;
            cmd.mul_rgba[3] = ma;
        }
    }

    cmd.mode = eff_mode;
    cmd.filter = plan->filter;
    cmd.addr_u = plan->addr_u;
    cmd.addr_v = plan->addr_v;
    cmd.blend = plan->blend;
    return umd_accel2d_emit_op(dev, (eff_mode == G7_2D_QUAD_MODE_SOLID) ? 0u : plan->src_alloc,
                               plan->dst_alloc, &cmd, sizeof(cmd));
}

static BOOLEAN umd_accel2d_build_blur8_cmd(const G7_A2D_DRAW_PLAN *plan,
                                           const G7_BLUR_PLAN *bplan,
                                           const G7_SW_VERT corners[4],
                                           G7_RENDER_CMD_BLUR8 *out_cmd,
                                           BOOLEAN *out_empty) {
    *out_empty = FALSE;
    FLOAT rx0 = corners[0].x, rx1 = corners[1].x;
    FLOAT ry0 = corners[0].y, ry1 = corners[2].y;
    if (!(rx1 > rx0 && ry1 > ry0)) {
        *out_empty = TRUE;
        return TRUE;
    }

    INT32 dx0 = (INT32)umd_ceil_to_int(rx0);
    INT32 dy0 = (INT32)umd_ceil_to_int(ry0);
    INT32 dx1 = (INT32)umd_ceil_to_int(rx1);
    INT32 dy1 = (INT32)umd_ceil_to_int(ry1);
    if (dx0 < (INT32)plan->clip.left)   dx0 = (INT32)plan->clip.left;
    if (dy0 < (INT32)plan->clip.top)    dy0 = (INT32)plan->clip.top;
    if (dx1 > (INT32)plan->clip.right)  dx1 = (INT32)plan->clip.right;
    if (dy1 > (INT32)plan->clip.bottom) dy1 = (INT32)plan->clip.bottom;
    if (dx0 >= dx1 || dy0 >= dy1) {
        *out_empty = TRUE;
        return TRUE;
    }

    double inv_w = 1.0 / ((double)rx1 - (double)rx0);
    double inv_h = 1.0 / ((double)ry1 - (double)ry0);
    double du_dx = 0.0, du_dy = 0.0, dv_dx = 0.0, dv_dy = 0.0;
    double base_u_tl = 0.0, base_v_tl = 0.0;

    umd_zero(out_cmd, sizeof(*out_cmd));
    for (UINT32 t = 0u; t < bplan->tap_count; ++t) {
        const G7_BLUR_TAP_SRC *ts = &bplan->taps[t];
        UINT iu = 4u * (UINT)ts->tc_u + (UINT)ts->lane_u;
        UINT iv = 4u * (UINT)ts->tc_v + (UINT)ts->lane_v;
        double u_tl = (double)corners[0].uv.c[iu] + (double)ts->off_u;
        double u_tr = (double)corners[1].uv.c[iu] + (double)ts->off_u;
        double u_bl = (double)corners[2].uv.c[iu] + (double)ts->off_u;
        double u_br = (double)corners[3].uv.c[iu] + (double)ts->off_u;
        double v_tl = (double)corners[0].uv.c[iv] + (double)ts->off_v;
        double v_tr = (double)corners[1].uv.c[iv] + (double)ts->off_v;
        double v_bl = (double)corners[2].uv.c[iv] + (double)ts->off_v;
        double v_br = (double)corners[3].uv.c[iv] + (double)ts->off_v;
        if (!umd_is_finite_d(u_tl) || !umd_is_finite_d(u_tr) || !umd_is_finite_d(u_bl) || !umd_is_finite_d(u_br) ||
            !umd_is_finite_d(v_tl) || !umd_is_finite_d(v_tr) || !umd_is_finite_d(v_bl) || !umd_is_finite_d(v_br))
            return FALSE;
        /* Verify affine planarity of tap UV across the 4 quad corners. */
        double err_u = u_br - (u_tr + u_bl - u_tl);
        double err_v = v_br - (v_tr + v_bl - v_tl);
        if (err_u < -1e-4 || err_u > 1e-4 || err_v < -1e-4 || err_v > 1e-4)
            return FALSE;

        double t_du_dx = (u_tr - u_tl) * inv_w;
        double t_du_dy = (u_bl - u_tl) * inv_h;
        double t_dv_dx = (v_tr - v_tl) * inv_w;
        double t_dv_dy = (v_bl - v_tl) * inv_h;
        if (t == 0u) {
            base_u_tl = u_tl;
            base_v_tl = v_tl;
            du_dx = t_du_dx;
            du_dy = t_du_dy;
            dv_dx = t_dv_dx;
            dv_dy = t_dv_dy;
            out_cmd->tap_du_bits[0] = g7_2d_f32_to_bits(0.0f);
            out_cmd->tap_dv_bits[0] = g7_2d_f32_to_bits(0.0f);
        } else {
            double d0 = t_du_dx - du_dx, d1 = t_du_dy - du_dy;
            double d2 = t_dv_dx - dv_dx, d3 = t_dv_dy - dv_dy;
            if (d0 < -1e-5 || d0 > 1e-5 || d1 < -1e-5 || d1 > 1e-5 ||
                d2 < -1e-5 || d2 > 1e-5 || d3 < -1e-5 || d3 > 1e-5)
                return FALSE;
            FLOAT fdu = (FLOAT)(u_tl - base_u_tl);
            FLOAT fdv = (FLOAT)(v_tl - base_v_tl);
            if (!umd_is_finite_f(fdu) || !umd_is_finite_f(fdv))
                return FALSE;
            out_cmd->tap_du_bits[t] = g7_2d_f32_to_bits(fdu);
            out_cmd->tap_dv_bits[t] = g7_2d_f32_to_bits(fdv);
        }
    }

    FLOAT u_base_f = (FLOAT)(base_u_tl + ((double)dx0 - (double)rx0) * du_dx +
                             ((double)dy0 - (double)ry0) * du_dy);
    FLOAT v_base_f = (FLOAT)(base_v_tl + ((double)dx0 - (double)rx0) * dv_dx +
                             ((double)dy0 - (double)ry0) * dv_dy);
    FLOAT du_dx_f = (FLOAT)du_dx;
    FLOAT dv_dy_f = (FLOAT)dv_dy;
    FLOAT du_dy_f = (FLOAT)du_dy;
    FLOAT dv_dx_f = (FLOAT)dv_dx;
    if (!umd_is_finite_f(u_base_f) || !umd_is_finite_f(v_base_f) ||
        !umd_is_finite_f(du_dx_f) || !umd_is_finite_f(dv_dy_f) ||
        !umd_is_finite_f(du_dy_f) || !umd_is_finite_f(dv_dx_f))
        return FALSE;

    out_cmd->hdr.opcode = G7_RENDER_OP_BLUR8;
    out_cmd->hdr.size_bytes = sizeof(*out_cmd);
    out_cmd->hdr.flags = (plan->src_is_xrgb ? G7_2D_BLUR_SRC_XRGB : 0u) |
                         (plan->dst_is_xrgb ? G7_2D_BLUR_DST_XRGB : 0u) |
                         ((plan->addr_u == G7_2D_ADDR_WRAP) ? G7_2D_BLUR_ADDR_U_WRAP : 0u) |
                         ((plan->addr_v == G7_2D_ADDR_WRAP) ? G7_2D_BLUR_ADDR_V_WRAP : 0u);
    out_cmd->dst_rect.left = dx0;
    out_cmd->dst_rect.top = dy0;
    out_cmd->dst_rect.right = dx1;
    out_cmd->dst_rect.bottom = dy1;
    out_cmd->clip_rect = out_cmd->dst_rect;
    out_cmd->uv_base_bits[0] = g7_2d_f32_to_bits(u_base_f);
    out_cmd->uv_base_bits[1] = g7_2d_f32_to_bits(v_base_f);
    out_cmd->du_dx_bits = g7_2d_f32_to_bits(du_dx_f);
    out_cmd->dv_dy_bits = g7_2d_f32_to_bits(dv_dy_f);
    out_cmd->du_dy_bits = g7_2d_f32_to_bits(du_dy_f);
    out_cmd->dv_dx_bits = g7_2d_f32_to_bits(dv_dx_f);
    out_cmd->border_argb = plan->border_argb;
    out_cmd->force_a = -1;
    out_cmd->blend = plan->blend;
    for (UINT32 t = 0u; t < 8u; ++t) {
        for (UINT32 c = 0u; c < 4u; ++c)
            out_cmd->tap_weight_bits[t][c] = g7_2d_f32_to_bits(bplan->tap_weight[t][c]);
    }
    for (UINT32 c = 0u; c < 4u; ++c)
        out_cmd->const_add_bits[c] = g7_2d_f32_to_bits(bplan->const_add[c]);
    return TRUE;
}

static __declspec(noinline) BOOLEAN
umd_accel2d_try_draw(G7_DEVICE *dev, const G7_VLAYOUT *vl,
                     D3DPRIMITIVETYPE prim_type, UINT prim_count,
                     INT64 base_stream0_bytes,
                     BOOLEAN indexed, const VOID *idx_ptr, UINT idx_stride,
                     UINT idx_byte_limit, UINT start_idx_bytes,
                     INT64 non_indexed_start_vert, INT64 base_vertex,
                     HRESULT *out_hr) {
    const G7_PIPELINE_STATE *st = &dev->state;
    G7_ACCEL2D_WORK *wk = (G7_ACCEL2D_WORK *)dev->accel2d_work;
    if (!wk || !dev->accel2d_caps)
        return FALSE;
    if (prim_type != D3DPT_TRIANGLELIST &&
        prim_type != D3DPT_TRIANGLESTRIP &&
        prim_type != D3DPT_TRIANGLEFAN)
        return FALSE;
    if (prim_count == 0u || prim_count > 256u)
        return FALSE;
    if (!dev->rt0 || dev->rt0_sub >= dev->rt0->surf_count || !dev->rt0->has_km_alloc ||
        dev->rt0->is_cubemap || dev->rt0->is_volume ||
        !umd_is_color32_format(dev->rt0->format))
        return FALSE;
    G7_SUBRES *rt_sub = &dev->rt0->subs[dev->rt0_sub];
    if (!rt_sub->has_km_alloc || rt_sub->app_locked)
        return FALSE;

    if (st->rs[D3DDDIRS_ZENABLE] != D3DZB_FALSE ||
        st->rs[D3DDDIRS_STENCILENABLE] != 0u ||
        st->rs[D3DDDIRS_FOGENABLE] != 0u ||
        st->rs[D3DDDIRS_ALPHATESTENABLE] != 0u ||
        st->rs[D3DDDIRS_SRGBWRITEENABLE] != 0u ||
        st->rs[D3DDDIRS_CLIPPLANEENABLE] != 0u ||
        st->rs[D3DDDIRS_FILLMODE] != D3DFILL_SOLID ||
        (st->rs[D3DDDIRS_COLORWRITEENABLE] & 0x0Fu) != 0x0Fu)
        return FALSE;

    BOOLEAN rt_is_xrgb = (dev->rt0->format == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE;
    UINT8 blend = 3u;
    if (!st->rs[D3DDDIRS_ALPHABLENDENABLE]) {
        blend = G7_2D_BLEND_OPAQUE;
    } else {
        UINT sb = st->rs[D3DDDIRS_SRCBLEND];
        UINT db = st->rs[D3DDDIRS_DESTBLEND];
        UINT bop = st->rs[D3DDDIRS_BLENDOP];
        BOOLEAN sep = st->rs[D3DDDIRS_SEPARATEALPHABLENDENABLE] ? TRUE : FALSE;
        BOOLEAN alpha_ok = (rt_is_xrgb || !sep ||
            (st->rs[D3DDDIRS_SRCBLENDALPHA] == sb &&
             st->rs[D3DDDIRS_DESTBLENDALPHA] == db &&
             st->rs[D3DDDIRS_BLENDOPALPHA] == bop)) ? TRUE : FALSE;
        if (bop == D3DBLENDOP_ADD && alpha_ok) {
            if (sb == D3DBLEND_ONE && db == D3DBLEND_ZERO)
                blend = G7_2D_BLEND_OPAQUE;
            else if (sb == D3DBLEND_ONE && db == D3DBLEND_INVSRCALPHA)
                blend = G7_2D_BLEND_PREMUL;
            else if (sb == D3DBLEND_SRCALPHA && db == D3DBLEND_INVSRCALPHA)
                blend = G7_2D_BLEND_STRAIGHT;
        }
    }
    if (blend >= 3u)
        return FALSE;

    /* Classify active pixel shader or simple single-stage fixed-function state. */
    G7_A2D_DRAW_PLAN plan;
    umd_zero(&plan, sizeof(plan));
    plan.blend = blend;
    plan.dst_is_xrgb = rt_is_xrgb;
    plan.dst_alloc = rt_sub->hAllocation;
    plan.force_a = -1;
    plan.mul_rgba[0] = 256u;
    plan.mul_rgba[1] = 256u;
    plan.mul_rgba[2] = 256u;
    plan.mul_rgba[3] = 256u;

    BOOLEAN is_textured = FALSE;
    if (st->ps != NULL) {
        const G7_SM2_PROGRAM *prog = &st->ps->program;
        const G7_SM2_INFO *pinfo = &prog->info;
        umd_sm2_resolve_ps_consts(prog, st->ps_constants, wk->eff_consts);
        UINT8 kind = pinfo->ps_fast_kind;

        if (kind == G7_SM2_PS_FAST_TEX) {
            if ((dev->accel2d_caps & G7_2D_CAP_QUAD2D) == 0u)
                return FALSE;
            if (!umd_accel2d_check_tex(st, pinfo->ps_fast_sampler, FALSE,
                                       &plan.src_alloc, &plan.src_is_xrgb,
                                       &plan.filter, &plan.addr_u, &plan.addr_v,
                                       &plan.border_argb))
                return FALSE;
            plan.quad_mode = G7_2D_QUAD_MODE_TEX;
            plan.tc_idx = pinfo->ps_fast_tc;
            plan.sampler_idx = pinfo->ps_fast_sampler;
            is_textured = TRUE;
        } else if (kind == G7_SM2_PS_FAST_TEX_MUL_C) {
            if ((dev->accel2d_caps & G7_2D_CAP_QUAD2D) == 0u)
                return FALSE;
            const FLOAT *mc = wk->eff_consts[pinfo->ps_fast_const_reg];
            if (!(mc[0] >= 0.0f && mc[0] <= 1.0f && mc[1] >= 0.0f && mc[1] <= 1.0f &&
                  mc[2] >= 0.0f && mc[2] <= 1.0f && mc[3] >= 0.0f && mc[3] <= 1.0f))
                return FALSE;
            if (!umd_accel2d_check_tex(st, pinfo->ps_fast_sampler, FALSE,
                                       &plan.src_alloc, &plan.src_is_xrgb,
                                       &plan.filter, &plan.addr_u, &plan.addr_v,
                                       &plan.border_argb))
                return FALSE;
            plan.mul_rgba[0] = (UINT16)(mc[0] * 256.0f + 0.5f);
            plan.mul_rgba[1] = (UINT16)(mc[1] * 256.0f + 0.5f);
            plan.mul_rgba[2] = (UINT16)(mc[2] * 256.0f + 0.5f);
            plan.mul_rgba[3] = (UINT16)(mc[3] * 256.0f + 0.5f);
            plan.quad_mode = (plan.mul_rgba[0] == 256u && plan.mul_rgba[1] == 256u &&
                              plan.mul_rgba[2] == 256u && plan.mul_rgba[3] == 256u)
                                 ? G7_2D_QUAD_MODE_TEX
                                 : G7_2D_QUAD_MODE_TEX_MUL;
            plan.tc_idx = pinfo->ps_fast_tc;
            plan.sampler_idx = pinfo->ps_fast_sampler;
            is_textured = TRUE;
        } else if (kind == G7_SM2_PS_FAST_TEX_MUL_V0) {
            if ((dev->accel2d_caps & G7_2D_CAP_QUAD2D) == 0u)
                return FALSE;
            if (!umd_accel2d_check_tex(st, pinfo->ps_fast_sampler, FALSE,
                                       &plan.src_alloc, &plan.src_is_xrgb,
                                       &plan.filter, &plan.addr_u, &plan.addr_v,
                                       &plan.border_argb))
                return FALSE;
            plan.quad_mode = G7_2D_QUAD_MODE_TEX_MUL;
            plan.need_const_v0 = TRUE;
            plan.tc_idx = pinfo->ps_fast_tc;
            plan.sampler_idx = pinfo->ps_fast_sampler;
            is_textured = TRUE;
        } else if (kind == G7_SM2_PS_FAST_SOLID_C) {
            if ((dev->accel2d_caps & G7_2D_CAP_QUAD2D) == 0u)
                return FALSE;
            const FLOAT *c = wk->eff_consts[pinfo->ps_fast_const_reg];
            plan.quad_mode = G7_2D_QUAD_MODE_SOLID;
            plan.solid_argb = umd_pack_color(c[0], c[1], c[2], c[3]);
        } else if (kind == G7_SM2_PS_FAST_SOLID_V0) {
            if ((dev->accel2d_caps & G7_2D_CAP_QUAD2D) == 0u)
                return FALSE;
            plan.quad_mode = G7_2D_QUAD_MODE_SOLID;
            plan.need_const_v0 = TRUE;
        } else if (kind == G7_SM2_PS_FAST_NONE && prog->insn_count == 3u &&
                   (dev->accel2d_caps & G7_2D_CAP_QUAD2D) != 0u &&
                   (pinfo->flags & (G7_SM2_FLAG_HAS_FLOW | G7_SM2_FLAG_HAS_TEXKILL |
                                    G7_SM2_FLAG_HAS_ODEPTH | G7_SM2_FLAG_HAS_TEXLDP |
                                    G7_SM2_FLAG_HAS_TEXLDB)) == 0u &&
                   pinfo->oc0_wmask == 0x0Fu) {
            /* Match dwmcore.dll opaque-window and opacity-fade 3-insn PS patterns. */
            const G7_SM2_INSN *i0 = &prog->insns[0];
            const G7_SM2_INSN *i1 = &prog->insns[1];
            const G7_SM2_INSN *i2 = &prog->insns[2];
            if (!umd_sm2_insn_is_texld_2d(pinfo, i0) ||
                !umd_sm2_dst_is_full_temp(i0->dst) ||
                (i0->dst.dst_mod & G7_SM2_DSTMOD_SAT) != 0u ||
                !umd_sm2_insn_is_mov_temp_to_oc0(i2, i1->dst.reg_num))
                return FALSE;
            UINT8 rK = i0->dst.reg_num;
            UINT8 sidx = i0->src[1].reg_num;
            if (!umd_accel2d_check_tex(st, sidx, FALSE,
                                       &plan.src_alloc, &plan.src_is_xrgb,
                                       &plan.filter, &plan.addr_u, &plan.addr_v,
                                       &plan.border_argb))
                return FALSE;
            if (i1->op == (UINT8)G7_SM2_OP_MOV &&
                i1->dst.reg_type == (UINT8)G7_SM2_REG_TEMP &&
                i1->dst.reg_num == rK && i1->dst.write_mask == 0x08u &&
                umd_sm2_dst_no_shift(i1->dst) &&
                i1->src[0].reg_type == (UINT8)G7_SM2_REG_CONST &&
                i1->src[0].reg_num < UMD_SM2_MAX_PS_CONSTS &&
                i1->src[0].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                UINT lane = G7_SM2_SWZ_LANE(i1->src[0].swizzle, 3u);
                FLOAT fa = wk->eff_consts[i1->src[0].reg_num][lane];
                plan.quad_mode = G7_2D_QUAD_MODE_TEX;
                plan.tc_idx = i0->src[0].reg_num;
                plan.sampler_idx = sidx;
                plan.force_a = (INT32)umd_f_to_u8(fa);
                is_textured = TRUE;
            } else if (i1->op == (UINT8)G7_SM2_OP_MUL && umd_sm2_dst_is_full_temp(i1->dst)) {
                const G7_SM2_SRC *cs = NULL;
                if (i1->src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                    i1->src[0].reg_num == rK && umd_sm2_src_is_plain(i1->src[0]) &&
                    i1->src[1].reg_type == (UINT8)G7_SM2_REG_CONST &&
                    i1->src[1].reg_num < UMD_SM2_MAX_PS_CONSTS &&
                    i1->src[1].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                    cs = &i1->src[1];
                } else if (i1->src[1].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                           i1->src[1].reg_num == rK && umd_sm2_src_is_plain(i1->src[1]) &&
                           i1->src[0].reg_type == (UINT8)G7_SM2_REG_CONST &&
                           i1->src[0].reg_num < UMD_SM2_MAX_PS_CONSTS &&
                           i1->src[0].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                    cs = &i1->src[0];
                }
                if (!cs)
                    return FALSE;
                const FLOAT *cr = wk->eff_consts[cs->reg_num];
                FLOAT c0 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 0u)];
                FLOAT c1 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 1u)];
                FLOAT c2 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 2u)];
                FLOAT c3 = cr[G7_SM2_SWZ_LANE(cs->swizzle, 3u)];
                if (!(c0 >= 0.0f && c0 <= 1.0f && c1 >= 0.0f && c1 <= 1.0f &&
                      c2 >= 0.0f && c2 <= 1.0f && c3 >= 0.0f && c3 <= 1.0f))
                    return FALSE;
                plan.mul_rgba[0] = (UINT16)(c0 * 256.0f + 0.5f);
                plan.mul_rgba[1] = (UINT16)(c1 * 256.0f + 0.5f);
                plan.mul_rgba[2] = (UINT16)(c2 * 256.0f + 0.5f);
                plan.mul_rgba[3] = (UINT16)(c3 * 256.0f + 0.5f);
                plan.quad_mode = (plan.mul_rgba[0] == 256u && plan.mul_rgba[1] == 256u &&
                                  plan.mul_rgba[2] == 256u && plan.mul_rgba[3] == 256u)
                                     ? G7_2D_QUAD_MODE_TEX
                                     : G7_2D_QUAD_MODE_TEX_MUL;
                plan.tc_idx = i0->src[0].reg_num;
                plan.sampler_idx = sidx;
                is_textured = TRUE;
            } else {
                return FALSE;
            }
        } else if (pinfo->ps_blur_candidate && (dev->accel2d_caps & G7_2D_CAP_BLUR8) != 0u) {
            if ((prim_count & 1u) != 0u)
                return FALSE;
            if (!umd_accel2d_check_tex(st, pinfo->ps_blur_sampler, TRUE,
                                       &plan.src_alloc, &plan.src_is_xrgb,
                                       &plan.filter, &plan.addr_u, &plan.addr_v,
                                       &plan.border_argb))
                return FALSE;
            plan.kind = 1u; /* BLUR8 */
            plan.sampler_idx = pinfo->ps_blur_sampler;
            plan.need_const_v0 = ((pinfo->input_mask & G7_SM2_PS_IN_COLOR0) != 0u) ? TRUE : FALSE;
            is_textured = TRUE;
        } else {
            return FALSE;
        }
    } else {
        /* Simple single-stage fixed-function textured quad (non-128x128 or textured). */
        if ((dev->accel2d_caps & G7_2D_CAP_QUAD2D) == 0u || st->rs[D3DDDIRS_SPECULARENABLE] != 0u)
            return FALSE;
        const UINT *s0 = st->tss[0];
        if (st->tss[1][D3DDDITSS_COLOROP] != D3DTOP_DISABLE)
            return FALSE;
        if (s0[D3DDDITSS_COLOROP] == D3DTOP_DISABLE) {
            plan.quad_mode = G7_2D_QUAD_MODE_SOLID;
            plan.need_const_v0 = TRUE;
        } else if (st->textures[0] != NULL && s0[D3DDDITSS_TEXCOORDINDEX] < G7_TEXTURE_INPUTS) {
            if (!umd_accel2d_check_tex(st, 0u, FALSE,
                                       &plan.src_alloc, &plan.src_is_xrgb,
                                       &plan.filter, &plan.addr_u, &plan.addr_v,
                                       &plan.border_argb))
                return FALSE;
            UINT cop = s0[D3DDDITSS_COLOROP];
            UINT ca1 = s0[D3DDDITSS_COLORARG1];
            UINT ca2 = s0[D3DDDITSS_COLORARG2];
            UINT aop = s0[D3DDDITSS_ALPHAOP];
            UINT aa1 = s0[D3DDDITSS_ALPHAARG1];
            UINT aa2 = s0[D3DDDITSS_ALPHAARG2];
            if (cop == D3DTOP_SELECTARG1 && ca1 == D3DTA_TEXTURE &&
                aop == D3DTOP_SELECTARG1 && aa1 == D3DTA_TEXTURE) {
                plan.quad_mode = G7_2D_QUAD_MODE_TEX;
            } else if (cop == D3DTOP_MODULATE &&
                       ((ca1 == D3DTA_TEXTURE && (ca2 == D3DTA_DIFFUSE || ca2 == D3DTA_CURRENT)) ||
                        (ca2 == D3DTA_TEXTURE && (ca1 == D3DTA_DIFFUSE || ca1 == D3DTA_CURRENT))) &&
                       aop == D3DTOP_MODULATE &&
                       ((aa1 == D3DTA_TEXTURE && (aa2 == D3DTA_DIFFUSE || aa2 == D3DTA_CURRENT)) ||
                        (aa2 == D3DTA_TEXTURE && (aa1 == D3DTA_DIFFUSE || aa1 == D3DTA_CURRENT)))) {
                plan.quad_mode = G7_2D_QUAD_MODE_TEX_MUL;
                plan.need_const_v0 = TRUE;
            } else {
                return FALSE;
            }
            plan.tc_idx = (UINT8)s0[D3DDDITSS_TEXCOORDINDEX];
            plan.sampler_idx = 0u;
            is_textured = TRUE;
        } else {
            return FALSE;
        }
    }

    /* NEVER intercept legacy 128x128 untextured G7Triangle V3/SM2 draws! */
    if (rt_sub->width == G7_TRI_EDGE && rt_sub->height == G7_TRI_EDGE && !is_textured)
        return FALSE;

    /* Validate index buffer bounds before accepting the draw. */
    UINT num_verts = (prim_type == D3DPT_TRIANGLELIST) ? (prim_count * 3u) : (prim_count + 2u);
    if (indexed) {
        if (!idx_ptr || (idx_stride != 2u && idx_stride != 4u) ||
            (idx_byte_limit != 0u &&
             ((UINT64)start_idx_bytes + (UINT64)num_verts * (UINT64)idx_stride >
              (UINT64)idx_byte_limit))) {
            *out_hr = E_INVALIDARG;
            return TRUE;
        }
    }

    /* Compute clip rect and viewport transform identically to umd_draw_common. */
    plan.clip = (RECT){ 0, 0, (LONG)rt_sub->width, (LONG)rt_sub->height };
    if (st->has_viewport) {
        RECT vp = {
            (LONG)st->viewport.X,
            (LONG)st->viewport.Y,
            (LONG)(st->viewport.X + st->viewport.Width),
            (LONG)(st->viewport.Y + st->viewport.Height),
        };
        if (!umd_clip_rect(vp, 0, 0, (LONG)rt_sub->width, (LONG)rt_sub->height, &plan.clip)) {
            *out_hr = S_OK;
            return TRUE;
        }
    }
    if (st->rs[D3DDDIRS_SCISSORTESTENABLE] && st->has_scissor) {
        if (!umd_clip_rect(st->scissor, plan.clip.left, plan.clip.top,
                           plan.clip.right, plan.clip.bottom, &plan.clip)) {
            *out_hr = S_OK;
            return TRUE;
        }
    }

    G7_VIEWPORT vp_xform;
    if (st->has_viewport) {
        vp_xform.x = (FLOAT)st->viewport.X;
        vp_xform.y = (FLOAT)st->viewport.Y;
        vp_xform.w = (FLOAT)st->viewport.Width;
        vp_xform.h = (FLOAT)st->viewport.Height;
    } else {
        vp_xform.x = 0.0f;
        vp_xform.y = 0.0f;
        vp_xform.w = (FLOAT)rt_sub->width;
        vp_xform.h = (FLOAT)rt_sub->height;
    }
    vp_xform.min_z = st->min_z;
    vp_xform.max_z = st->max_z;

    UINT cull = st->rs[D3DDDIRS_CULLMODE];
    BOOLEAN flat = (st->rs[D3DDDIRS_SHADEMODE] == D3DSHADE_FLAT) ? TRUE : FALSE;

    /* Fast path: 1-quad (prim_count == 2) or 1-triangle (prim_count == 1). */
    if (prim_count <= 2u) {
        BOOLEAN skip[2] = { FALSE, FALSE };
        BOOLEAN need_clip[2] = { FALSE, FALSE };
        for (UINT p = 0u; p < prim_count; ++p) {
            if (!umd_accel2d_fetch_tri(st, vl, prim_type, p, base_stream0_bytes,
                                       indexed, idx_ptr, idx_stride, start_idx_bytes,
                                       non_indexed_start_vert, base_vertex, &vp_xform,
                                       &wk->quad_v[p * 3u], &skip[p], &need_clip[p]))
                return FALSE;
            if (need_clip[p])
                return FALSE; /* Rare near/far clipped draw: fall back cleanly to CPU. */
            if (!skip[p] && !umd_accel2d_tri_cull_ok(&wk->quad_v[p * 3u], cull))
                skip[p] = TRUE;
            if (!skip[p] && !umd_accel2d_tri_affine_ok(&wk->quad_v[p * 3u], &plan, flat))
                return FALSE;
        }

        if (plan.kind == 1u) {
            /* BLUR8: requires 2 triangles forming an axis-aligned rectangle. */
            if (prim_count != 2u)
                return FALSE;
            if (skip[0] && skip[1]) {
                *out_hr = S_OK;
                return TRUE;
            }
            if (skip[0] || skip[1])
                return FALSE;
            G7_SW_VERT corners[4];
            if (!umd_accel2d_detect_rect(&wk->quad_v[0], &wk->quad_v[3], corners))
                return FALSE;
            const FLOAT *cv0 = NULL;
            FLOAT v0_arr[4];
            if (plan.need_const_v0) {
                v0_arr[0] = corners[0].r; v0_arr[1] = corners[0].g;
                v0_arr[2] = corners[0].b; v0_arr[3] = corners[0].a;
                if (!flat) {
                    for (UINT c = 1u; c < 4u; ++c) {
                        if (corners[c].r != v0_arr[0] || corners[c].g != v0_arr[1] ||
                            corners[c].b != v0_arr[2] || corners[c].a != v0_arr[3])
                            return FALSE;
                    }
                }
                cv0 = v0_arr;
            }
            if (!umd_accel2d_analyze_blur8(&st->ps->program, wk->eff_consts, cv0, wk))
                return FALSE;
            G7_RENDER_CMD_BLUR8 bcmd;
            BOOLEAN empty = FALSE;
            if (!umd_accel2d_build_blur8_cmd(&plan, &wk->blur_plan, corners, &bcmd, &empty))
                return FALSE;
            if (empty) {
                *out_hr = S_OK;
                return TRUE;
            }
            HRESULT hr = umd_accel2d_emit_op(dev, plan.src_alloc, plan.dst_alloc,
                                             &bcmd, sizeof(bcmd));
            if (FAILED(hr))
                return FALSE;
            *out_hr = S_OK;
            return TRUE;
        }

        /* QUAD2D: coalesce 2 triangles into 1 IS_RECT dispatch when possible. */
        if (prim_count == 2u && !skip[0] && !skip[1]) {
            G7_SW_VERT corners[4];
            if (umd_accel2d_detect_rect(&wk->quad_v[0], &wk->quad_v[3], corners)) {
                BOOLEAN rect_ok = TRUE;
                if (plan.quad_mode != G7_2D_QUAD_MODE_SOLID) {
                    UINT tb = 4u * (UINT)plan.tc_idx;
                    FLOAT du = corners[3].uv.c[tb] -
                               (corners[1].uv.c[tb] + corners[2].uv.c[tb] - corners[0].uv.c[tb]);
                    FLOAT dv = corners[3].uv.c[tb + 1u] -
                               (corners[1].uv.c[tb + 1u] + corners[2].uv.c[tb + 1u] - corners[0].uv.c[tb + 1u]);
                    if (umd_abs_f(du) > 1e-4f || umd_abs_f(dv) > 1e-4f)
                        rect_ok = FALSE;
                }
                if (rect_ok && plan.need_const_v0) {
                    if (corners[1].r != corners[0].r || corners[1].g != corners[0].g ||
                        corners[1].b != corners[0].b || corners[1].a != corners[0].a ||
                        corners[2].r != corners[0].r || corners[2].g != corners[0].g ||
                        corners[2].b != corners[0].b || corners[2].a != corners[0].a ||
                        corners[3].r != corners[0].r || corners[3].g != corners[0].g ||
                        corners[3].b != corners[0].b || corners[3].a != corners[0].a)
                        rect_ok = FALSE;
                }
                if (rect_ok) {
                    HRESULT hr = umd_accel2d_emit_quad_tri(dev, &plan,
                                                           &corners[0], &corners[1], &corners[2],
                                                           TRUE);
                    if (FAILED(hr))
                        return FALSE;
                    *out_hr = S_OK;
                    return TRUE;
                }
            }
        }

        for (UINT p = 0u; p < prim_count; ++p) {
            if (skip[p])
                continue;
            const G7_SW_VERT *tv = &wk->quad_v[p * 3u];
            HRESULT hr = umd_accel2d_emit_quad_tri(dev, &plan, &tv[0], &tv[1], &tv[2], FALSE);
            if (FAILED(hr))
                return FALSE;
        }
        *out_hr = S_OK;
        return TRUE;
    }

    /* Multi-primitive path (3..256 triangles): atomic 2-pass validation then emission. */
    if (plan.kind == 1u) {
        /* Multi-quad BLUR8 (TRIANGLELIST pairs of axis-aligned quads, e.g. dirty rects). */
        if (prim_type != D3DPT_TRIANGLELIST || (prim_count & 1u) != 0u)
            return FALSE;
        /* Pass 1: validate every quad pair and analyze blur shader once if !need_const_v0. */
        if (!plan.need_const_v0) {
            if (!umd_accel2d_analyze_blur8(&st->ps->program, wk->eff_consts, NULL, wk))
                return FALSE;
        }
        for (UINT p = 0u; p < prim_count; p += 2u) {
            BOOLEAN s0 = FALSE, s1 = FALSE, c0 = FALSE, c1 = FALSE;
            if (!umd_accel2d_fetch_tri(st, vl, prim_type, p, base_stream0_bytes,
                                       indexed, idx_ptr, idx_stride, start_idx_bytes,
                                       non_indexed_start_vert, base_vertex, &vp_xform,
                                       &wk->quad_v[0], &s0, &c0) ||
                !umd_accel2d_fetch_tri(st, vl, prim_type, p + 1u, base_stream0_bytes,
                                       indexed, idx_ptr, idx_stride, start_idx_bytes,
                                       non_indexed_start_vert, base_vertex, &vp_xform,
                                       &wk->quad_v[3], &s1, &c1) || c0 || c1)
                return FALSE;
            if (!s0 && !umd_accel2d_tri_cull_ok(&wk->quad_v[0], cull)) s0 = TRUE;
            if (!s1 && !umd_accel2d_tri_cull_ok(&wk->quad_v[3], cull)) s1 = TRUE;
            if (s0 && s1)
                continue;
            if (s0 || s1)
                return FALSE;
            if (!umd_accel2d_tri_affine_ok(&wk->quad_v[0], &plan, flat) ||
                !umd_accel2d_tri_affine_ok(&wk->quad_v[3], &plan, flat))
                return FALSE;
            G7_SW_VERT corners[4];
            if (!umd_accel2d_detect_rect(&wk->quad_v[0], &wk->quad_v[3], corners))
                return FALSE;
            if (plan.need_const_v0) {
                FLOAT v0_arr[4] = { corners[0].r, corners[0].g, corners[0].b, corners[0].a };
                if (!flat) {
                    for (UINT c = 1u; c < 4u; ++c) {
                        if (corners[c].r != v0_arr[0] || corners[c].g != v0_arr[1] ||
                            corners[c].b != v0_arr[2] || corners[c].a != v0_arr[3])
                            return FALSE;
                    }
                }
                if (!umd_accel2d_analyze_blur8(&st->ps->program, wk->eff_consts, v0_arr, wk))
                    return FALSE;
            }
            G7_RENDER_CMD_BLUR8 bcmd;
            BOOLEAN empty = FALSE;
            if (!umd_accel2d_build_blur8_cmd(&plan, &wk->blur_plan, corners, &bcmd, &empty))
                return FALSE;
        }
        /* Pass 2: emit all validated blur quads. */
        for (UINT p = 0u; p < prim_count; p += 2u) {
            BOOLEAN s0 = FALSE, s1 = FALSE, c0 = FALSE, c1 = FALSE;
            (void)umd_accel2d_fetch_tri(st, vl, prim_type, p, base_stream0_bytes,
                                        indexed, idx_ptr, idx_stride, start_idx_bytes,
                                        non_indexed_start_vert, base_vertex, &vp_xform,
                                        &wk->quad_v[0], &s0, &c0);
            (void)umd_accel2d_fetch_tri(st, vl, prim_type, p + 1u, base_stream0_bytes,
                                        indexed, idx_ptr, idx_stride, start_idx_bytes,
                                        non_indexed_start_vert, base_vertex, &vp_xform,
                                        &wk->quad_v[3], &s1, &c1);
            if (!s0 && !umd_accel2d_tri_cull_ok(&wk->quad_v[0], cull)) s0 = TRUE;
            if (!s1 && !umd_accel2d_tri_cull_ok(&wk->quad_v[3], cull)) s1 = TRUE;
            if (s0 && s1)
                continue;
            G7_SW_VERT corners[4];
            (void)umd_accel2d_detect_rect(&wk->quad_v[0], &wk->quad_v[3], corners);
            if (plan.need_const_v0) {
                FLOAT v0_arr[4] = { corners[0].r, corners[0].g, corners[0].b, corners[0].a };
                (void)umd_accel2d_analyze_blur8(&st->ps->program, wk->eff_consts, v0_arr, wk);
            }
            G7_RENDER_CMD_BLUR8 bcmd;
            BOOLEAN empty = FALSE;
            (void)umd_accel2d_build_blur8_cmd(&plan, &wk->blur_plan, corners, &bcmd, &empty);
            if (!empty) {
                HRESULT hr = umd_accel2d_emit_op(dev, plan.src_alloc, plan.dst_alloc,
                                                 &bcmd, sizeof(bcmd));
                if (FAILED(hr))
                    return FALSE;
            }
        }
        *out_hr = S_OK;
        return TRUE;
    }

    /* Multi-primitive QUAD2D: Pass 1 validate all triangles atomically. */
    for (UINT p = 0u; p < prim_count; ++p) {
        BOOLEAN skip = FALSE, need_clip = FALSE;
        if (!umd_accel2d_fetch_tri(st, vl, prim_type, p, base_stream0_bytes,
                                   indexed, idx_ptr, idx_stride, start_idx_bytes,
                                   non_indexed_start_vert, base_vertex, &vp_xform,
                                   &wk->quad_v[0], &skip, &need_clip) || need_clip)
            return FALSE;
        if (!skip && !umd_accel2d_tri_cull_ok(&wk->quad_v[0], cull))
            skip = TRUE;
        if (!skip && !umd_accel2d_tri_affine_ok(&wk->quad_v[0], &plan, flat))
            return FALSE;
    }
    /* Pass 2: emit (coalescing adjacent TRIANGLELIST pairs into IS_RECT when possible). */
    for (UINT p = 0u; p < prim_count; ) {
        if (prim_type == D3DPT_TRIANGLELIST && p + 1u < prim_count) {
            BOOLEAN s0 = FALSE, s1 = FALSE, c0 = FALSE, c1 = FALSE;
            (void)umd_accel2d_fetch_tri(st, vl, prim_type, p, base_stream0_bytes,
                                        indexed, idx_ptr, idx_stride, start_idx_bytes,
                                        non_indexed_start_vert, base_vertex, &vp_xform,
                                        &wk->quad_v[0], &s0, &c0);
            (void)umd_accel2d_fetch_tri(st, vl, prim_type, p + 1u, base_stream0_bytes,
                                        indexed, idx_ptr, idx_stride, start_idx_bytes,
                                        non_indexed_start_vert, base_vertex, &vp_xform,
                                        &wk->quad_v[3], &s1, &c1);
            if (!s0 && !umd_accel2d_tri_cull_ok(&wk->quad_v[0], cull)) s0 = TRUE;
            if (!s1 && !umd_accel2d_tri_cull_ok(&wk->quad_v[3], cull)) s1 = TRUE;
            if (!s0 && !s1) {
                G7_SW_VERT corners[4];
                if (umd_accel2d_detect_rect(&wk->quad_v[0], &wk->quad_v[3], corners)) {
                    BOOLEAN rect_ok = TRUE;
                    if (plan.quad_mode != G7_2D_QUAD_MODE_SOLID) {
                        UINT tb = 4u * (UINT)plan.tc_idx;
                        FLOAT du = corners[3].uv.c[tb] -
                                   (corners[1].uv.c[tb] + corners[2].uv.c[tb] - corners[0].uv.c[tb]);
                        FLOAT dv = corners[3].uv.c[tb + 1u] -
                                   (corners[1].uv.c[tb + 1u] + corners[2].uv.c[tb + 1u] - corners[0].uv.c[tb + 1u]);
                        if (umd_abs_f(du) > 1e-4f || umd_abs_f(dv) > 1e-4f)
                            rect_ok = FALSE;
                    }
                    if (rect_ok && plan.need_const_v0) {
                        if (corners[1].r != corners[0].r || corners[1].g != corners[0].g ||
                            corners[1].b != corners[0].b || corners[1].a != corners[0].a ||
                            corners[2].r != corners[0].r || corners[2].g != corners[0].g ||
                            corners[2].b != corners[0].b || corners[2].a != corners[0].a ||
                            corners[3].r != corners[0].r || corners[3].g != corners[0].g ||
                            corners[3].b != corners[0].b || corners[3].a != corners[0].a)
                            rect_ok = FALSE;
                    }
                    if (rect_ok) {
                        HRESULT hr = umd_accel2d_emit_quad_tri(dev, &plan,
                                                               &corners[0], &corners[1], &corners[2],
                                                               TRUE);
                        if (FAILED(hr))
                            return FALSE;
                        p += 2u;
                        continue;
                    }
                }
            }
            if (!s0) {
                HRESULT hr = umd_accel2d_emit_quad_tri(dev, &plan,
                                                       &wk->quad_v[0], &wk->quad_v[1], &wk->quad_v[2],
                                                       FALSE);
                if (FAILED(hr))
                    return FALSE;
            }
            if (!s1) {
                HRESULT hr = umd_accel2d_emit_quad_tri(dev, &plan,
                                                       &wk->quad_v[3], &wk->quad_v[4], &wk->quad_v[5],
                                                       FALSE);
                if (FAILED(hr))
                    return FALSE;
            }
            p += 2u;
            continue;
        }
        BOOLEAN skip = FALSE, need_clip = FALSE;
        (void)umd_accel2d_fetch_tri(st, vl, prim_type, p, base_stream0_bytes,
                                    indexed, idx_ptr, idx_stride, start_idx_bytes,
                                    non_indexed_start_vert, base_vertex, &vp_xform,
                                    &wk->quad_v[0], &skip, &need_clip);
        if (!skip && umd_accel2d_tri_cull_ok(&wk->quad_v[0], cull)) {
            HRESULT hr = umd_accel2d_emit_quad_tri(dev, &plan,
                                                   &wk->quad_v[0], &wk->quad_v[1], &wk->quad_v[2],
                                                   FALSE);
            if (FAILED(hr))
                return FALSE;
        }
        p++;
    }
    *out_hr = S_OK;
    return TRUE;
}

#define G7_UMD_RENDER3D_DRAW
#include "umd_render3d.inc"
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

    if (dev->accel2d_caps != 0u &&
        !(dev->state.vs && dev->state.vs->is_sm3) &&
        !(dev->state.ps && dev->state.ps->is_sm3)) {
        HRESULT gpu_hr = S_OK;
        if (umd_accel2d_try_draw(dev, &vl, prim_type, prim_count, base_stream0_bytes,
                                 indexed, idx_ptr, idx_stride, idx_byte_limit,
                                 start_idx_bytes, non_indexed_start_vert, base_vertex,
                                 &gpu_hr)) {
            return gpu_hr;
        }
    }

    if ((dev->r3d.caps & G7_3D_CAP_RENDER3D) != 0u ||
        (dev->state.vs && dev->state.vs->is_sm3) ||
        (dev->state.ps && dev->state.ps->is_sm3)) {
        HRESULT r3d_hr = S_OK;
        if (umd_r3d_try_draw(dev, &vl, prim_type, prim_count, base_stream0_bytes,
                             indexed, idx_ptr, idx_stride, idx_byte_limit,
                             start_idx_bytes, non_indexed_start_vert, base_vertex,
                             &r3d_hr)) {
            return r3d_hr;
        }
    }

    UINT active_tex_mask = 0u;
    if (dev->state.ps) {
        active_tex_mask = dev->state.ps->program.info.ps_sampled_mask;
    } else {
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            if (dev->state.tss[i][D3DDDITSS_COLOROP] == D3DTOP_DISABLE)
                break;
            if (dev->state.textures[i] != NULL)
                active_tex_mask |= (1u << i);
        }
    }
    /* Flush pending GPU ops and drain/SYNC_READ every involved KM allocation
     * BEFORE acquiring any pfnLockCb (avoids dxgmms1 0x10E lock-order violation
     * from pfnEscapeCb(HardwareAccess=1) while rt0 is locked). */
    if (dev->pending_blts.rect_count > 0u || dev->accel2d_batch.op_count > 0u ||
        dev->r3d.op_count > 0u) {
        HRESULT flush_hr = umd_flush_gpu(dev);
        if (FAILED(flush_hr))
            return flush_hr;
    }
    if (dev->accel2d_caps || dev->r3d.caps) {
        umd_accel2d_prepare_subres(dev, dev->rt0, dev->rt0_sub);
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            if ((active_tex_mask & (1u << i)) == 0u) continue;
            G7_RESOURCE *tex = dev->state.textures[i];
            if (!tex || tex->surf_count == 0u || tex->surf_count > G7_MAX_SUBRESOURCES)
                continue;
            UINT first = 0u;
            while (first < i && ((active_tex_mask & (1u << first)) == 0u ||
                                 tex != dev->state.textures[first]))
                ++first;
            if (first < i) continue;
            for (UINT s = 0u; s < tex->surf_count; ++s) {
                if (tex == dev->rt0 && s == dev->rt0_sub)
                    continue;
                umd_accel2d_prepare_subres(dev, tex, s);
            }
        }
        if (dev->ds && dev->ds_sub < dev->ds->surf_count && dev->ds->is_depth_stencil) {
            BOOLEAN pre_z = (z_enable == D3DZB_TRUE) ? TRUE : FALSE;
            BOOLEAN pre_s = (dev->state.rs[D3DDDIRS_STENCILENABLE] != 0u &&
                             umd_depth_has_stencil(dev->ds->format)) ? TRUE : FALSE;
            if (pre_z || pre_s)
                umd_accel2d_prepare_subres(dev, dev->ds, dev->ds_sub);
        }
    }
#endif

    G7_MAPPED_SUBRES rt_map;
    HRESULT hr = umd_map_subres_ex(dev, dev->rt0, dev->rt0_sub, FALSE, FALSE, FALSE, &rt_map);
    if (FAILED(hr))
        return hr;

    G7_RASTER_CTX rc;
    umd_zero(&rc, sizeof(rc));
#ifdef G7_LAB_PS20
    rc.dev = dev;
    UINT8 *rt16_tmp = NULL;
#endif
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
    if (dev->rt0->format == D3DDDIFMT_R5G6B5) {
        SIZE_T tmp_pitch = (SIZE_T)rt_map.width * 4u;
        SIZE_T tmp_bytes = tmp_pitch * (SIZE_T)rt_map.height;
        rt16_tmp = (UINT8 *)umd_alloc(tmp_bytes);
        if (!rt16_tmp) {
            umd_unmap_subres(dev, &rt_map);
            return E_OUTOFMEMORY;
        }
        for (UINT y = 0u; y < rt_map.height; y++) {
            const UINT16 *srow = (const UINT16 *)((const UINT8 *)rt_map.ptr + (SIZE_T)y * rt_map.pitch);
            UINT32 *drow = (UINT32 *)(rt16_tmp + (SIZE_T)y * tmp_pitch);
            for (UINT x = 0u; x < rt_map.width; x++) {
                UINT v = srow[x];
                UINT r5 = (v >> 11u) & 31u;
                UINT g6 = (v >> 5u) & 63u;
                UINT b5 = v & 31u;
                UINT r8 = (r5 << 3u) | (r5 >> 2u);
                UINT g8 = (g6 << 2u) | (g6 >> 4u);
                UINT b8 = (b5 << 3u) | (b5 >> 2u);
                drow[x] = 0xFF000000u | (r8 << 16u) | (g8 << 8u) | b8;
            }
        }
        rc.rt_ptr = rt16_tmp;
        rc.rt_pitch = (UINT)tmp_pitch;
        rc.rt_is_xrgb = TRUE;
    }
#endif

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
    G7_MAPPED_SUBRES *extra_maps = NULL;
    G7_TEX_MIP *extra_mips = NULL;
    UINT extra_map_count = 0u;
#endif
    G7_MAPPED_SUBRES maps[G7_TEXTURE_INPUTS] = {0};
#ifdef G7_LAB_PS20
    UINT total_extra_subs = 0u;
    for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
        if ((active_tex_mask & (1u << i)) == 0u) continue;
        G7_RESOURCE *tex = dev->state.textures[i];
        if (!tex) continue;
        UINT first = 0u;
        while (first < i && ((active_tex_mask & (1u << first)) == 0u ||
                             tex != dev->state.textures[first]))
            ++first;
        if (first < i) continue;
        if (tex->surf_count == 0u || tex->surf_count > G7_MAX_SUBRESOURCES) {
            hr = D3DDDIERR_INVALIDCALL;
            goto release_maps;
        }
        if (tex->surf_count > 1u)
            total_extra_subs += tex->surf_count;
    }
    if (total_extra_subs > 0u) {
        extra_maps = (G7_MAPPED_SUBRES *)umd_alloc((SIZE_T)total_extra_subs * sizeof(*extra_maps));
        extra_mips = (G7_TEX_MIP *)umd_alloc((SIZE_T)total_extra_subs * sizeof(*extra_mips));
        if (!extra_maps || !extra_mips) {
            hr = E_OUTOFMEMORY;
            goto release_maps;
        }
    }
    for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
        if ((active_tex_mask & (1u << i)) == 0u) continue;
        G7_RESOURCE *tex = dev->state.textures[i];
        if (!tex) continue;
        G7_TEX_VIEW *view = &rc.tex[i];
        UINT first = 0u;
        while (first < i && ((active_tex_mask & (1u << first)) == 0u ||
                             tex != dev->state.textures[first]))
            ++first;
        if (first < i) {
            *view = rc.tex[first];
            if (view->subs == &rc.tex[first].sub0)
                view->subs = &view->sub0;
        } else {
            if (tex->surf_count == 1u) {
                const G7_MAPPED_SUBRES *m;
                if (tex == dev->rt0 && dev->rt0_sub == 0u) {
                    m = &rt_map;
                } else {
                    hr = umd_map_subres_ex(dev, tex, 0u, TRUE, FALSE, FALSE, &maps[i]);
                    if (FAILED(hr)) goto release_maps;
                    m = &maps[i];
                }
                view->sub0.ptr = (const UINT8 *)m->ptr;
                view->sub0.pitch = m->pitch;
                view->sub0.slice_pitch = m->slice_pitch;
                view->sub0.width = m->width;
                view->sub0.height = m->height;
                view->sub0.depth = m->depth ? m->depth : 1u;
                view->subs = &view->sub0;
            } else {
                UINT base = extra_map_count;
                for (UINT s = 0u; s < tex->surf_count; ++s) {
                    const G7_MAPPED_SUBRES *m;
                    if (tex == dev->rt0 && s == dev->rt0_sub) {
                        m = &rt_map;
                    } else {
                        hr = umd_map_subres_ex(dev, tex, s, TRUE, FALSE, FALSE,
                                               &extra_maps[extra_map_count]);
                        if (FAILED(hr)) goto release_maps;
                        m = &extra_maps[extra_map_count];
                    }
                    G7_TEX_MIP *tm = &extra_mips[extra_map_count];
                    tm->ptr = (const UINT8 *)m->ptr;
                    tm->pitch = m->pitch;
                    tm->slice_pitch = m->slice_pitch;
                    tm->width = m->width;
                    tm->height = m->height;
                    tm->depth = m->depth ? m->depth : 1u;
                    extra_map_count++;
                }
                view->subs = &extra_mips[base];
                view->sub0 = extra_mips[base];
            }
            view->surf_count = tex->surf_count;
            UINT mips = tex->mip_levels;
            if (tex->is_cubemap) {
                if (tex->surf_count < 6u) {
                    hr = D3DDDIERR_INVALIDCALL;
                    goto release_maps;
                }
                UINT face_mips = tex->surf_count / 6u;
                if (mips == 0u || mips > face_mips)
                    mips = face_mips;
            } else {
                if (mips == 0u || mips > tex->surf_count)
                    mips = tex->surf_count;
            }
            if (mips == 0u)
                mips = 1u;
            view->mip_levels = mips;
            view->format = tex->format;
            view->is_cubemap = tex->is_cubemap;
            view->is_volume = tex->is_volume;
            view->is_srgb_fmt = umd_format_supports_srgb(tex->format);
        }
        view->stage = i;
        view->fast_mode = 0u;
        view->fast_addr_u = 0u;
        view->fast_addr_v = 0u;
        view->fast_xrgb = FALSE;
        if (!view->is_cubemap && !view->is_volume && view->mip_levels == 1u &&
            view->sub0.ptr && view->sub0.width != 0u && view->sub0.height != 0u &&
            (view->format == D3DDDIFMT_A8R8G8B8 || view->format == D3DDDIFMT_X8R8G8B8) &&
            dev->state.tss[i][D3DDDITSS_SRGBTEXTURE] == 0u) {
            UINT minf = dev->state.tss[i][D3DDDITSS_MINFILTER];
            UINT magf = dev->state.tss[i][D3DDDITSS_MAGFILTER];
            UINT au = dev->state.tss[i][D3DDDITSS_ADDRESSU];
            UINT av = dev->state.tss[i][D3DDDITSS_ADDRESSV];
            UINT eff_min = (minf == D3DDDITEXF_LINEAR) ? 2u :
                           (minf == D3DDDITEXF_ANISOTROPIC ? 3u : 1u);
            UINT eff_mag = (magf == D3DDDITEXF_LINEAR) ? 2u :
                           (magf == D3DDDITEXF_ANISOTROPIC ? 3u : 1u);
            if (eff_min == eff_mag && (eff_min == 1u || eff_min == 2u) &&
                (au == D3DTADDRESS_CLAMP || au == D3DTADDRESS_WRAP) &&
                (av == D3DTADDRESS_CLAMP || av == D3DTADDRESS_WRAP)) {
                view->fast_mode = (UINT8)eff_min;
                view->fast_addr_u = (au == D3DTADDRESS_WRAP) ? 1u : 0u;
                view->fast_addr_v = (av == D3DTADDRESS_WRAP) ? 1u : 0u;
                view->fast_xrgb = (view->format == D3DDDIFMT_X8R8G8B8) ? TRUE : FALSE;
            }
        }
        rc.textured = TRUE;
    }

    if (dev->state.ps) {
        const G7_SM2_INFO *pinfo = &dev->state.ps->program.info;
        umd_sm2_resolve_ps_consts(&dev->state.ps->program, dev->state.ps_constants,
                                  rc.ps_eff_consts);
        rc.has_ps_eff_consts = TRUE;
        UINT8 tc_mask = 0u;
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            if ((pinfo->input_mask & (G7_SM2_PS_IN_TEX0 << i)) != 0u)
                tc_mask |= (UINT8)(1u << i);
        }
        rc.tc_mask = tc_mask;
        rc.ps_need_v0 = ((pinfo->input_mask & G7_SM2_PS_IN_COLOR0) != 0u) ? TRUE : FALSE;
        rc.need_specular = ((pinfo->input_mask & G7_SM2_PS_IN_COLOR1) != 0u) ? TRUE : FALSE;

        BOOLEAN need_d = FALSE;
        if ((pinfo->flags & (G7_SM2_FLAG_HAS_TEXLD | G7_SM2_FLAG_HAS_TEXLDP |
                             G7_SM2_FLAG_HAS_TEXLDB)) != 0u) {
            for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
                if ((pinfo->ps_sampled_mask & (1u << i)) == 0u)
                    continue;
                const G7_TEX_VIEW *v = &rc.tex[i];
                if (!v->subs || v->fast_mode != 0u)
                    continue;
                UINT minf = dev->state.tss[i][D3DDDITSS_MINFILTER];
                UINT magf = dev->state.tss[i][D3DDDITSS_MAGFILTER];
                UINT mipf = dev->state.tss[i][D3DDDITSS_MIPFILTER];
                UINT max_mip = dev->state.tss[i][D3DDDITSS_MAXMIPLEVEL];
                BOOLEAN min_lin = (minf == D3DDDITEXF_LINEAR || minf == D3DDDITEXF_ANISOTROPIC)
                                      ? TRUE : FALSE;
                BOOLEAN mag_lin = (magf == D3DDDITEXF_LINEAR || magf == D3DDDITEXF_ANISOTROPIC)
                                      ? TRUE : FALSE;
                BOOLEAN single_mip = (v->mip_levels <= 1u || mipf == D3DDDITEXF_NONE ||
                                      max_mip >= v->mip_levels - 1u) ? TRUE : FALSE;
                if (v->is_cubemap || v->is_volume || !single_mip ||
                    minf == D3DDDITEXF_ANISOTROPIC || min_lin != mag_lin) {
                    need_d = TRUE;
                    break;
                }
            }
        }
        rc.ps_need_derivs = need_d;
    } else {
        UINT8 tc_mask = 0u;
        BOOLEAN need_d = FALSE;
        BOOLEAN need_spec = dev->state.rs[D3DDDIRS_SPECULARENABLE] ? TRUE : FALSE;
        for (UINT i = 0u; i < G7_TEXTURE_INPUTS; ++i) {
            const UINT *stage = dev->state.tss[i];
            if (stage[D3DDDITSS_COLOROP] == D3DTOP_DISABLE)
                break;
            if ((stage[D3DDDITSS_COLORARG1] & D3DTA_SELECTMASK) == D3DTA_SPECULAR ||
                (stage[D3DDDITSS_COLORARG2] & D3DTA_SELECTMASK) == D3DTA_SPECULAR ||
                (stage[D3DDDITSS_ALPHAARG1] & D3DTA_SELECTMASK) == D3DTA_SPECULAR ||
                (stage[D3DDDITSS_ALPHAARG2] & D3DTA_SELECTMASK) == D3DTA_SPECULAR)
                need_spec = TRUE;
            const G7_TEX_VIEW *v = &rc.tex[i];
            if (v->subs) {
                UINT coord = stage[D3DDDITSS_TEXCOORDINDEX];
                if (coord < G7_TEXTURE_INPUTS)
                    tc_mask |= (UINT8)(1u << coord);
                UINT minf = stage[D3DDDITSS_MINFILTER];
                UINT magf = stage[D3DDDITSS_MAGFILTER];
                if (v->is_cubemap || v->is_volume || v->mip_levels > 1u ||
                    minf == D3DDDITEXF_ANISOTROPIC || minf != magf)
                    need_d = TRUE;
            }
        }
        rc.tc_mask = tc_mask;
        rc.ff_need_derivs = need_d;
        rc.need_specular = need_spec;
    }
#else
    for (UINT i = 0; i < G7_TEXTURE_INPUTS; ++i) {
        G7_RESOURCE *tex = dev->state.textures[i];
        if (!tex) continue;
        G7_TEX_VIEW *view = &rc.tex[i];
        UINT first = 0;
        while (first < i && tex != dev->state.textures[first]) ++first;
        if (first < i) {
            *view = rc.tex[first];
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
#endif

#ifdef G7_LAB_PS20
    if (dev->ds && dev->ds_sub < dev->ds->surf_count && dev->ds->is_depth_stencil) {
        BOOLEAN want_z = (z_enable == D3DZB_TRUE) ? TRUE : FALSE;
        BOOLEAN has_s = umd_depth_has_stencil(dev->ds->format);
        BOOLEAN want_s = (dev->state.rs[D3DDDIRS_STENCILENABLE] != 0u && has_s) ? TRUE : FALSE;
        if (want_z || want_s) {
            hr = umd_map_subres_ex(dev, dev->ds, dev->ds_sub, FALSE, FALSE, FALSE, &ds_map);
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

    rc.fast_write = (!dev->state.rs[D3DDDIRS_SRGBWRITEENABLE] &&
                     !dev->state.rs[D3DDDIRS_FOGENABLE] &&
                     !dev->state.rs[D3DDDIRS_ALPHATESTENABLE] &&
                     !rc.use_z &&
                     !rc.use_stencil &&
                     (dev->state.rs[D3DDDIRS_COLORWRITEENABLE] & 0x0Fu) == 0x0Fu)
                    ? TRUE : FALSE;
    if (!dev->state.rs[D3DDDIRS_ALPHABLENDENABLE]) {
        rc.fast_blend = 0u;
    } else {
        UINT sb = dev->state.rs[D3DDDIRS_SRCBLEND];
        UINT db = dev->state.rs[D3DDDIRS_DESTBLEND];
        UINT bop = dev->state.rs[D3DDDIRS_BLENDOP];
        BOOLEAN sep = dev->state.rs[D3DDDIRS_SEPARATEALPHABLENDENABLE] ? TRUE : FALSE;
        BOOLEAN alpha_ok = (rc.rt_is_xrgb || !sep ||
            (dev->state.rs[D3DDDIRS_SRCBLENDALPHA] == sb &&
             dev->state.rs[D3DDDIRS_DESTBLENDALPHA] == db &&
             dev->state.rs[D3DDDIRS_BLENDOPALPHA] == bop)) ? TRUE : FALSE;
        if (bop == D3DBLENDOP_ADD && alpha_ok) {
            if (sb == D3DBLEND_ONE && db == D3DBLEND_ZERO)
                rc.fast_blend = 0u;
            else if (sb == D3DBLEND_ONE && db == D3DBLEND_INVSRCALPHA)
                rc.fast_blend = 1u;
            else if (sb == D3DBLEND_SRCALPHA && db == D3DBLEND_INVSRCALPHA)
                rc.fast_blend = 2u;
            else
                rc.fast_blend = 3u;
        } else {
            rc.fast_blend = 3u;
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
    BOOLEAN allow_offload = !rc.use_z && !rc.use_stencil &&
                            !dev->state.rs[D3DDDIRS_SRGBWRITEENABLE] &&
                            !dev->state.rs[D3DDDIRS_SPECULARENABLE] &&
                            !rc.need_specular;
    G7_RUNS *queue = NULL;
    vl.defer_sm2 = allow_offload && vl.use_vs &&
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
                    if (!vl.use_vs && allow_offload && umd_tri_offload_uv_const(&dev->state, v) &&
                        umd_queue_triangle(dev, &rc, &queue, v))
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
            if (allow_offload && umd_tri_offload_uv_const(&dev->state, v) &&
                umd_queue_triangle(dev, &rc, &queue, v)) continue;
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
    if (rt16_tmp) {
        SIZE_T tmp_pitch = (SIZE_T)rt_map.width * 4u;
        for (UINT y = 0u; y < rt_map.height; y++) {
            const UINT32 *srow = (const UINT32 *)(rt16_tmp + (SIZE_T)y * tmp_pitch);
            UINT16 *drow = (UINT16 *)((UINT8 *)rt_map.ptr + (SIZE_T)y * rt_map.pitch);
            for (UINT x = 0u; x < rt_map.width; x++)
                drow[x] = umd_argb_to_rgb565(srow[x]);
        }
        umd_free(rt16_tmp);
    }
    umd_unmap_subres(dev, &ds_map);
    for (UINT i = extra_map_count; i > 0u; --i)
        umd_unmap_subres(dev, &extra_maps[i - 1u]);
    umd_free(extra_maps);
    umd_free(extra_mips);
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
    if (pData->Flags.End) {
#ifdef G7_LAB_PS20
        /* Flush pending GPU commands non-blockingly and record fence targets;
         * retirement is polled asynchronously in G7UmdGetQueryData so DWM and
         * apps never stall synchronously inside IssueQuery. */
        if (dev->r3d.op_count > 0u || dev->accel2d_batch.op_count > 0u ||
            dev->pending_blts.rect_count > 0u)
            (void)umd_flush_gpu(dev);
        q->r3d_sync_alloc = (dev->r3d.caps && dev->r3d.last_dst) ? dev->r3d.last_dst : 0u;
        q->a2d_sync_alloc = (dev->accel2d_caps && dev->accel2d_last_dst) ? dev->accel2d_last_dst : 0u;
        if (q->r3d_sync_alloc || q->a2d_sync_alloc) {
            q->pending = TRUE;
            q->signaled = FALSE;
        } else {
            q->pending = FALSE;
            q->signaled = TRUE;
        }
#else
        q->signaled = TRUE;
#endif
    }
    return S_OK;
}

static HRESULT APIENTRY G7UmdGetQueryData(HANDLE hDevice, CONST D3DDDIARG_GETQUERYDATA *pData) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev || !pData)
        return E_INVALIDARG;
    G7_QUERY *q = umd_find_query(dev, pData->hQuery);
    if (!q)
        return D3DDDIERR_INVALIDHANDLE;
#ifdef G7_LAB_PS20
    if (q->pending) {
        if (q->r3d_sync_alloc) {
            if (!umd_poll_alloc_retired(dev, q->r3d_sync_alloc)) {
                if (pData->pData)
                    *(BOOL *)pData->pData = FALSE;
                return S_FALSE;
            }
            if (dev->r3d.last_dst == q->r3d_sync_alloc)
                dev->r3d.last_dst = 0u;
            q->r3d_sync_alloc = 0u;
        }
        if (q->a2d_sync_alloc) {
            if (!umd_poll_alloc_retired(dev, q->a2d_sync_alloc)) {
                if (pData->pData)
                    *(BOOL *)pData->pData = FALSE;
                return S_FALSE;
            }
            if (dev->accel2d_last_dst == q->a2d_sync_alloc)
                dev->accel2d_last_dst = 0u;
            q->a2d_sync_alloc = 0u;
        }
        q->pending = FALSE;
        q->signaled = TRUE;
    }
#endif
    if (pData->pData)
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
