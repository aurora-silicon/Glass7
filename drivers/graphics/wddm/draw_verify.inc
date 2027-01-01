/* SPDX-License-Identifier: MIT
 * Real D3D9Ex HAL draws. Check every pixel in a separately locked system
 * surface so the proof also covers command ordering, pitch and writeback. */
#define VERIFY_DRAW(call) do { hr = (call); if (FAILED(hr)) goto cleanup; } while (0)

static DWORD stripe_color(UINT stripe) {
    return 0xff000000u | ((stripe + 1u) * 0x010103u);
}

enum verify_image { TWO_TEXTURES, STRIPES, EIGHT_TEXTURES, PACKED_VERTEX, LINEAR_STRETCH };

static HRESULT verify_surface(IDirect3DDevice9 *dev, enum verify_image image, UINT *matched) {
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
                DWORD want = image == STRIPES ? stripe_color(y / 4 * 4 + x / 32)
                                  : (x < 64 ? 0xff304080u : 0xff508020u);
                if (image == EIGHT_TEXTURES) {
                    /* Each sampler changes one bit at a different column. */
                    want = 0;
                    for (UINT i = 0; i < 8; ++i) {
                        UINT right = (x >= 8u + 16u * i) ^ (i & 1u);
                        want |= 1u << (i + (right ? 8u : 16u));
                    }
                }
                if (image == PACKED_VERTEX) want = 0x143c32;
                if (image == LINEAR_STRETCH) {
                    UINT red = x < 32 ? 0 : x >= 96 ? 128 : 2 * x - 63;
                    UINT green = y < 32 ? 0 : y >= 96 ? 128 : 2 * y - 63;
                    want = (red << 16) | (green << 8);
                }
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

/* Compile the same texture sum with two or eight independent operands. */
static void verify_textures(IDirect3DDevice9 *dev, int shader, UINT count) {
    static const DWORD colors[2][2] = {{0xff102040u, 0xff104010u}, {0xff404010u, 0xff202040u}};
    DWORD program[1 + 8 * (6 + 4) + 7 * 4 + 4], *p = program;
    float quad[4 * (4 + 2 * 8)];
    UINT stride = 4 + count * 2;
    IDirect3DTexture9 *textures[8] = {NULL};
    if (count != 2 && count != 8) return;
    *p++ = 0xffff0200;
    for (UINT i = 0; i < count; ++i) {
        *p++ = 0x0200001f; *p++ = 0x80000000; *p++ = 0xb0030000 | i; /* dcl ti.xy */
    }
    for (UINT i = 0; i < count; ++i) {
        *p++ = 0x0200001f; *p++ = 0x90000000; *p++ = 0xa00f0800 | i; /* dcl_2d si */
    }
    for (UINT i = 0; i < count; ++i) {
        *p++ = 0x03000042; *p++ = 0x800f0000 | i; /* texld ri,ti,si */
        *p++ = 0xb0e40000 | i; *p++ = 0xa0e40800 | i;
    }
    for (UINT i = 1; i < count; ++i) {
        *p++ = 0x03000002; *p++ = 0x800f0000; /* add r0,r0,ri */
        *p++ = 0x80e40000; *p++ = 0x80e40000 | i;
    }
    *p++ = 0x02000001; *p++ = 0x800f0800; *p++ = 0x80e40000; *p++ = 0x0000ffff;
    for (UINT j = 0; j < 4; ++j) {
        float *v = quad + j * stride;
        v[0] = (j & 1) ? 127.5f : -0.5f;
        v[1] = (j & 2) ? 127.5f : -0.5f;
        v[2] = 0.5f;
        v[3] = 1;
        for (UINT i = 0; i < count; ++i) {
            float u = count == 2 ? (float)(j & 1) :
                0.5f + (v[0] + 0.5f - (float)(8 + 16 * i)) / 256.0f;
            v[4 + i * 2] = (i & 1) ? 1.0f - u : u;
            v[5 + i * 2] = 0.5f;
        }
    }
    IDirect3DPixelShader9 *ps = NULL;
    UINT matched = 0, step = 1;
    HRESULT hr;
    g_step = "multi";
    setup_d3d_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff080808u, 1, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | (count << D3DFVF_TEXCOUNT_SHIFT)));
    for (UINT i = 0; i < count; ++i) {
        D3DLOCKED_RECT lr;
        step = 2 + 2 * i;
        VERIFY_DRAW(IDirect3DDevice9_CreateTexture(dev, 2, 1, 1, D3DUSAGE_DYNAMIC,
                     D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &textures[i], NULL));
        VERIFY_DRAW(IDirect3DTexture9_LockRect(textures[i], 0, &lr, NULL, D3DLOCK_DISCARD));
        ((DWORD *)lr.pBits)[0] = count == 2 ? colors[i][0] : 0xff000000u | (1u << (16 + i));
        ((DWORD *)lr.pBits)[1] = count == 2 ? colors[i][1] : 0xff000000u | (1u << (8 + i));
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
    hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, stride * sizeof(float));
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) {
        step = 8;
        hr = verify_surface(dev, count == 8 ? EIGHT_TEXTURES : TWO_TEXTURES, &matched);
    }
cleanup:
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    if (ps) IDirect3DPixelShader9_Release(ps);
    for (UINT i = 0; i < count; ++i) {
        if (i) {
            IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_COLOROP, D3DTOP_DISABLE);
            IDirect3DDevice9_SetTextureStageState(dev, i, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        }
        IDirect3DDevice9_SetTexture(dev, i, NULL);
        if (textures[i]) IDirect3DTexture9_Release(textures[i]);
    }
    lb_reset(count == 8 ? (shader ? "eight_ps" : "eight_ff") : (shader ? "multi_ps" : "multi_ff"));
    lb_kv_hex("hr", (DWORD)hr);
    lb_kv_u32("step", step);
    lb_kv_u32("matched", matched);
    lb_emit();
}

static void verify_packed(IDirect3DDevice9 *dev) {
    static const D3DVERTEXELEMENT9 decl[] = {
        {0,  0, D3DDECLTYPE_SHORT4N, 0, D3DDECLUSAGE_POSITION, 0},
        {0,  8, D3DDECLTYPE_UBYTE4N, 0, D3DDECLUSAGE_COLOR, 0},
        {0, 12, D3DDECLTYPE_UBYTE4,  0, D3DDECLUSAGE_TEXCOORD, 0},
        {0, 16, D3DDECLTYPE_SHORT2N, 0, D3DDECLUSAGE_TEXCOORD, 1},
        D3DDECL_END()
    };
    static const DWORD vertex[] = {
        0xfffe0200,
        0x0200001f, 0x80000000, 0x900f0000,
        0x0200001f, 0x8000000a, 0x900f0001,
        0x0200001f, 0x80000005, 0x900f0002,
        0x0200001f, 0x80010005, 0x900f0003,
        0x02000001, 0xc00f0000, 0x90e40000,             /* mov oPos,v0 */
        0x02000001, 0x800f0000, 0x90e40001,             /* mov r0,v1 */
        0x03000005, 0x800f0000, 0x80e40000, 0x90e40002, /* mul r0,r0,v2 */
        0x03000005, 0x80030000, 0x80e40000, 0x90e40003, /* mul r0.xy,r0,v3 */
        0x02000023, 0x800f0000, 0x80e40000,             /* abs r0,r0 */
        0x02000001, 0xd00f0000, 0x80e40000,             /* mov oD0,r0 */
        0x0000ffff
    };
    static const DWORD pixel[] = {0xffff0200, 0x0200001f, 0x80000000, 0x900f0000,
                                  0x02000001, 0x800f0000, 0x90e40000,
                                  0x02000001, 0x800f0800, 0x80e40000, 0x0000ffff};
    struct { SHORT p[4]; BYTE a[4], b[4]; SHORT c[2]; } quad[4];
    IDirect3DVertexDeclaration9 *vd = NULL;
    IDirect3DVertexShader9 *vs = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    UINT matched = 0, step = 0;
    HRESULT hr;
    for (UINT i = 0; i < 4; ++i) {
        quad[i].p[0] = (i & 1) ? 32767 : -32768;
        quad[i].p[1] = (i & 2) ? -32768 : 32767;
        quad[i].p[2] = 16384; quad[i].p[3] = 32767;
        quad[i].a[0] = 20; quad[i].a[1] = 40; quad[i].a[2] = 10; quad[i].a[3] = 255;
        quad[i].b[0] = 2; quad[i].b[1] = 3; quad[i].b[2] = 5; quad[i].b[3] = 1;
        quad[i].c[0] = 16384; quad[i].c[1] = -16384;
    }
    setup_d3d_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff080808u, 1, 0));
    step = 1;
    VERIFY_DRAW(IDirect3DDevice9_CreateVertexDeclaration(dev, decl, &vd));
    step = 2;
    VERIFY_DRAW(IDirect3DDevice9_CreateVertexShader(dev, vertex, &vs));
    step = 3;
    VERIFY_DRAW(IDirect3DDevice9_CreatePixelShader(dev, pixel, &ps));
    step = 4;
    VERIFY_DRAW(IDirect3DDevice9_SetVertexDeclaration(dev, vd));
    step = 5;
    VERIFY_DRAW(IDirect3DDevice9_SetVertexShader(dev, vs));
    step = 6;
    VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, ps));
    step = 7;
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    step = 8;
    hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) {
        step = 9;
        hr = verify_surface(dev, PACKED_VERTEX, &matched);
    }
cleanup:
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    IDirect3DDevice9_SetVertexShader(dev, NULL);
    IDirect3DDevice9_SetVertexDeclaration(dev, NULL);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (vs) IDirect3DVertexShader9_Release(vs);
    if (vd) IDirect3DVertexDeclaration9_Release(vd);
    lb_reset("packed");
    lb_kv_hex("hr", (DWORD)hr);
    if (FAILED(hr)) lb_kv_u32("failed_step", step);
    lb_kv_u32("matched", matched);
    lb_emit();
}

static void verify_stretch(IDirect3DDevice9 *dev) {
    IDirect3DSurface9 *src = NULL, *bb = NULL;
    D3DSURFACE_DESC desc;
    UINT matched = 0;
    HRESULT hr;
    VERIFY_DRAW(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb));
    VERIFY_DRAW(IDirect3DSurface9_GetDesc(bb, &desc));
    VERIFY_DRAW(IDirect3DDevice9_CreateRenderTarget(dev, 2, 2, desc.Format,
                        D3DMULTISAMPLE_NONE, 0, FALSE, &src, NULL));
    for (LONG i = 0; i < 4; ++i) {
        RECT r = {i % 2, i / 2, i % 2 + 1, i / 2 + 1};
        DWORD color = 0xff000000u | (i & 1 ? 0x800000 : 0) | (i & 2 ? 0x8000 : 0);
        VERIFY_DRAW(IDirect3DDevice9_ColorFill(dev, src, &r, color));
    }
    VERIFY_DRAW(IDirect3DDevice9_StretchRect(dev, src, NULL, bb, NULL, D3DTEXF_LINEAR));
    hr = verify_surface(dev, LINEAR_STRETCH, &matched);
cleanup:
    if (bb) IDirect3DSurface9_Release(bb);
    if (src) IDirect3DSurface9_Release(src);
    lb_reset("stretch");
    lb_kv_hex("hr", (DWORD)hr);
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
    if (SUCCEEDED(hr)) hr = verify_surface(dev, STRIPES, &matched);
cleanup:
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    if (ps) IDirect3DPixelShader9_Release(ps);
    lb_reset("grid");
    lb_kv_hex("hr", (DWORD)hr);
    lb_kv_u32("matched", matched);
    lb_emit();
}
#undef VERIFY_DRAW
