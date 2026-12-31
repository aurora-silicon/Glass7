/* SPDX-License-Identifier: MIT
 * Real D3D9Ex HAL draws. Check every pixel in a separately locked system
 * surface so the proof also covers command ordering, pitch and writeback. */
#define VERIFY_DRAW(call) do { hr = (call); if (FAILED(hr)) goto cleanup; } while (0)

static DWORD stripe_color(UINT stripe) {
    return 0xff000000u | ((stripe + 1u) * 0x010103u);
}

static HRESULT verify_surface(IDirect3DDevice9 *dev, int grid, UINT *matched) {
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT lr;
    HRESULT hr;
    *matched = 0;
    VERIFY_DRAW(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb));
    VERIFY_DRAW(IDirect3DSurface9_GetDesc(bb, &desc));
    if (desc.Width != 128 || desc.Height != 128 ||
        (desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8)) {
        hr = E_FAIL;
        goto cleanup;
    }
    VERIFY_DRAW(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, 128, 128, desc.Format,
                                                            D3DPOOL_SYSTEMMEM, &sys, NULL));
    VERIFY_DRAW(IDirect3DDevice9_GetRenderTargetData(dev, bb, sys));
    VERIFY_DRAW(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    if (lr.pBits && lr.Pitch >= 512) {
        for (UINT y = 0; y < 128; ++y) {
            const DWORD *row = (const DWORD *)((const BYTE *)lr.pBits + y * (UINT)lr.Pitch);
            for (UINT x = 0; x < 128; ++x) {
                DWORD want = grid ? stripe_color(y / 4 * 4 + x / 32)
                                  : (x < 64 ? 0xff304080u : 0xff508020u);
                if (((row[x] ^ want) & 0xffffffu) == 0) ++*matched;
            }
        }
    }
    VERIFY_DRAW(IDirect3DSurface9_UnlockRect(sys));
    if (*matched != 16384) hr = E_FAIL;
cleanup:
    if (sys) IDirect3DSurface9_Release(sys);
    if (bb) IDirect3DSurface9_Release(bb);
    return hr;
}

/* Two opposed texture-coordinate sets. Each half of the surface must
 * contain one sample from each texture, combined through CURRENT or ADD. */
static void verify_textures(IDirect3DDevice9 *dev, int shader) {
    static const DWORD colors[2][2] = {{0xff102040u, 0xff104010u}, {0xff404010u, 0xff202040u}};
    static const DWORD program[] = {
        0xffff0200,
        0x0200001f, 0x80000000, 0xb0030000, /* dcl t0.xy */
        0x0200001f, 0x80000000, 0xb0030001, /* dcl t1.xy */
        0x0200001f, 0x90000000, 0xa00f0800, /* dcl_2d s0 */
        0x0200001f, 0x90000000, 0xa00f0801, /* dcl_2d s1 */
        0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800, /* texld r0,t0,s0 */
        0x03000042, 0x800f0001, 0xb0e40001, 0xa0e40801, /* texld r1,t1,s1 */
        0x03000002, 0x800f0000, 0x80e40000, 0x80e40001, /* add r0,r0,r1 */
        0x02000001, 0x800f0800, 0x80e40000, 0x0000ffff /* mov oC0,r0 */
    };
    static const struct { float x, y, z, rhw, u, v, u1, v1; } quad[] = {
        {-0.5f,-0.5f,0.5f,1,0,0.5f,1,0.5f}, {127.5f,-0.5f,0.5f,1,1,0.5f,0,0.5f},
        {-0.5f,127.5f,0.5f,1,0,0.5f,1,0.5f}, {127.5f,127.5f,0.5f,1,1,0.5f,0,0.5f}
    };
    IDirect3DTexture9 *textures[2] = {NULL, NULL};
    IDirect3DPixelShader9 *ps = NULL;
    UINT matched = 0, step = 1;
    HRESULT hr;
    g_step = "multi";
    setup_d3d_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff080808u, 1, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX2));
    for (UINT i = 0; i < 2; ++i) {
        D3DLOCKED_RECT lr;
        step = 2 + 2 * i;
        VERIFY_DRAW(IDirect3DDevice9_CreateTexture(dev, 2, 1, 1, D3DUSAGE_DYNAMIC,
                     D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &textures[i], NULL));
        VERIFY_DRAW(IDirect3DTexture9_LockRect(textures[i], 0, &lr, NULL, D3DLOCK_DISCARD));
        ((DWORD *)lr.pBits)[0] = colors[i][0];
        ((DWORD *)lr.pBits)[1] = colors[i][1];
        VERIFY_DRAW(IDirect3DTexture9_UnlockRect(textures[i], 0));
        ++step;
        VERIFY_DRAW(IDirect3DDevice9_SetTexture(dev, i, (IDirect3DBaseTexture9 *)textures[i]));
        VERIFY_DRAW(IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_COLOROP,
                                                         i ? D3DTOP_ADD : D3DTOP_SELECTARG1));
        VERIFY_DRAW(IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_COLORARG1, D3DTA_TEXTURE));
        VERIFY_DRAW(IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_COLORARG2, D3DTA_CURRENT));
        VERIFY_DRAW(IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1));
        VERIFY_DRAW(IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_ALPHAARG1, D3DTA_TEXTURE));
    }
    step = 6;
    if (shader) {
        VERIFY_DRAW(IDirect3DDevice9_CreatePixelShader(dev, program, &ps));
        VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, ps));
    }
    step = 7;
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) {
        step = 8;
        hr = verify_surface(dev, 0, &matched);
    }
cleanup:
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    if (ps) IDirect3DPixelShader9_Release(ps);
    for (UINT i = 0; i < 2; ++i) {
        IDirect3DDevice9_SetTexture(dev, i, NULL);
        if (textures[i]) IDirect3DTexture9_Release(textures[i]);
    }
    IDirect3DDevice9_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice9_SetTextureStageState(dev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    lb_reset(shader ? "multi_ps" : "multi_ff");
    lb_kv_hex("hr", (DWORD)hr);
    lb_kv_u32("step", step);
    lb_kv_u32("matched", matched);
    lb_emit();
}

static void verify_ring(IDirect3DDevice9 *dev) {
    /* No texture is bound. Constant t1 per triangle is still a shader
     * input, and losing it on the opaque path changes every stripe. */
    static const DWORD grid_ps[] = {
        0xffff0200,
        0x0200001f, 0x80000000, 0x900f0000, /* dcl v0 */
        0x0200001f, 0x80000000, 0xb0030001, /* dcl t1.xy */
        0x02000001, 0x800f0000, 0x90e40000, /* mov r0,v0 */
        0x02000001, 0x80030000, 0xb0e40001, /* mov r0.xy,t1 */
        0x02000001, 0x800f0800, 0x80e40000, /* mov oC0,r0 */
        0x0000ffff
    };
    typedef struct { float x, y, z, rhw; DWORD color; float u, v, u1, v1; } GridVertex;
    static GridVertex v[3 * 2048];
    IDirect3DPixelShader9 *ps = NULL;
    static const UINT corner[6] = {0, 1, 3, 0, 3, 2};
    UINT matched = 0;
    HRESULT hr;
    g_step = "grid";
    setup_d3d_states(dev);
    for (UINT tile = 0; tile < 1024; ++tile) {
        for (UINT i = 0; i < 6; ++i) {
            GridVertex *p = &v[tile * 6 + i];
            p->x = (float)(4 * (tile % 32 + (corner[i] & 1))) - 0.5f;
            p->y = (float)(4 * (tile / 32 + (corner[i] >> 1))) - 0.5f;
            /* Negative XY makes Win7 software VP clip and split the first
             * row/column into separate draws. Zero covers the same first
             * pixel under the D3D9 inclusion rule. Retain 127.5 at the
             * far edge to address all 128 pixels without spilling over. */
            if (p->x < 0) p->x = 0;
            if (p->y < 0) p->y = 0;
            p->z = 0.5f;
            p->rhw = 1;
            DWORD stripe = stripe_color(tile / 8);
            p->color = stripe & 0xff0000ffu;
            p->u1 = ((stripe >> 16) & 255u) / 255.0f;
            p->v1 = ((stripe >> 8) & 255u) / 255.0f;
        }
    }
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff080808u, 1, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX2));
    VERIFY_DRAW(IDirect3DDevice9_CreatePixelShader(dev, grid_ps, &ps));
    VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, ps));
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    /* Two complete rows per call, below the runtime's UP scratch limit. */
    for (UINT start = 0; start < 2048; start += 128) {
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 128,
                                             v + start * 3, sizeof(v[0]));
        if (FAILED(hr)) break;
    }
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) hr = verify_surface(dev, 1, &matched);
cleanup:
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    if (ps) IDirect3DPixelShader9_Release(ps);
    lb_reset("grid");
    lb_kv_hex("hr", (DWORD)hr);
    lb_kv_u32("matched", matched);
    lb_emit();
}
#undef VERIFY_DRAW
