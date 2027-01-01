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

/* ---- FL 9_1 / Aero / WinSAT E2E capability & format verification probes ----
 *
 * Every draw here either binds a texture, enables SPECULARENABLE / PS v1, or
 * enables SRGBWRITEENABLE, so umd_encode_triangle rejects it and the exact
 * 137 native GPU submissions remain untouched. Large buffers live in .bss to
 * avoid compiler-generated ___chkstk_ms in this freestanding -nostdlib binary.
 */

static DWORD        g_fl91_fb[128u * 128u];
static D3DGAMMARAMP g_fl91_gamma_orig;
static D3DGAMMARAMP g_fl91_gamma_custom;
static D3DGAMMARAMP g_fl91_gamma_rb;
static D3DCAPS9     g_fl91_caps;

static const DWORD g_fl91_tex2d_ps[] = {
    0xFFFF0200u,                           /* ps_2_0 */
    0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu
};

static const DWORD g_fl91_tex2d_a_ps[] = {
    0xFFFF0200u,                           /* ps_2_0 */
    0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x02000001u, 0x800F0000u, 0x80FF0000u, /* mov r0, r0.wwww */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu
};

static const DWORD g_fl91_snorm_ps[] = {
    0xFFFF0200u,                           /* ps_2_0 */
    0x05000051u, 0xA00F0000u, 0x3F000000u, 0x3F000000u, 0x3F000000u, 0x3F000000u, /* def c0, 0.5, 0.5, 0.5, 0.5 */
    0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x04000004u, 0x800F0000u, 0x80E40000u, 0xA0E40000u, 0xA0E40000u, /* mad r0, r0, c0, c0 */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu
};

static const DWORD g_fl91_snorm_a_ps[] = {
    0xFFFF0200u,                           /* ps_2_0 */
    0x05000051u, 0xA00F0000u, 0x3F000000u, 0x3F000000u, 0x3F000000u, 0x3F000000u, /* def c0, 0.5, 0.5, 0.5, 0.5 */
    0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x04000004u, 0x800F0000u, 0x80E40000u, 0xA0E40000u, 0xA0E40000u, /* mad r0, r0, c0, c0 */
    0x02000001u, 0x800F0000u, 0x80FF0000u, /* mov r0, r0.wwww */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu
};

static void fl91_reset_states(IDirect3DDevice9 *dev) {
    setup_d3d_states(dev);
    IDirect3DDevice9_SetVertexDeclaration(dev, NULL);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SPECULARENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAXMIPLEVEL, 0u);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPMAPLODBIAS, 0u);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_SRGBTEXTURE, FALSE);
}

static HRESULT fl91_init_readback(IDirect3DDevice9 *dev,
                                  IDirect3DSurface9 **out_bb,
                                  IDirect3DSurface9 **out_sys) {
    D3DSURFACE_DESC desc;
    HRESULT hr;
    *out_bb = NULL;
    *out_sys = NULL;
    hr = IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, out_bb);
    if (FAILED(hr)) return hr;
    hr = IDirect3DSurface9_GetDesc(*out_bb, &desc);
    if (FAILED(hr)) return hr;
    if (desc.Width != 128u || desc.Height != 128u ||
        (desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8))
        return E_FAIL;
    return IDirect3DDevice9_CreateOffscreenPlainSurface(
        dev, 128u, 128u, desc.Format, D3DPOOL_SYSTEMMEM, out_sys, NULL);
}

static HRESULT fl91_readback(IDirect3DDevice9 *dev,
                             IDirect3DSurface9 *bb,
                             IDirect3DSurface9 *sys) {
    D3DLOCKED_RECT lr;
    HRESULT hr = IDirect3DDevice9_GetRenderTargetData(dev, bb, sys);
    if (FAILED(hr)) return hr;
    hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY);
    if (FAILED(hr)) return hr;
    if (!lr.pBits || lr.Pitch < 512) {
        IDirect3DSurface9_UnlockRect(sys);
        return E_FAIL;
    }
    for (UINT y = 0u; y < 128u; ++y) {
        copy_bytes(g_fl91_fb + y * 128u,
                   (const BYTE *)lr.pBits + y * (UINT)lr.Pitch,
                   128u * sizeof(DWORD));
    }
    return IDirect3DSurface9_UnlockRect(sys);
}

static int fl91_rgb_near(DWORD px, UINT r, UINT g, UINT b, UINT tol) {
    UINT pr = (px >> 16) & 0xFFu;
    UINT pg = (px >>  8) & 0xFFu;
    UINT pb =  px        & 0xFFu;
    UINT dr = pr >= r ? pr - r : r - pr;
    UINT dg = pg >= g ? pg - g : g - pg;
    UINT db = pb >= b ? pb - b : b - pb;
    return (dr <= tol && dg <= tol && db <= tol) ? 1 : 0;
}

static int fl91_region_match(UINT x0, UINT y0, UINT x1, UINT y1,
                             UINT r, UINT g, UINT b, UINT tol) {
    for (UINT y = y0; y < y1; ++y) {
        const DWORD *row = g_fl91_fb + y * 128u;
        for (UINT x = x0; x < x1; ++x) {
            if (!fl91_rgb_near(row[x], r, g, b, tol))
                return 0;
        }
    }
    return 1;
}

static HRESULT fl91_upload_2d_tex(IDirect3DDevice9 *dev, UINT w, UINT h, D3DFORMAT fmt,
                                  const BYTE *data, UINT row_bytes, UINT row_count,
                                  IDirect3DTexture9 **out_gpu) {
    IDirect3DTexture9 *sys = NULL, *gpu = NULL;
    D3DLOCKED_RECT lr;
    HRESULT hr;
    *out_gpu = NULL;
    hr = IDirect3DDevice9_CreateTexture(dev, w, h, 1u, 0u, fmt, D3DPOOL_SYSTEMMEM, &sys, NULL);
    if (FAILED(hr)) goto done;
    hr = IDirect3DDevice9_CreateTexture(dev, w, h, 1u, 0u, fmt, D3DPOOL_DEFAULT, &gpu, NULL);
    if (FAILED(hr)) goto done;
    hr = IDirect3DTexture9_LockRect(sys, 0u, &lr, NULL, 0u);
    if (FAILED(hr)) goto done;
    if (!lr.pBits || lr.Pitch < (INT)row_bytes) {
        IDirect3DTexture9_UnlockRect(sys, 0u);
        hr = E_FAIL;
        goto done;
    }
    for (UINT y = 0u; y < row_count; ++y) {
        copy_bytes((BYTE *)lr.pBits + y * (UINT)lr.Pitch,
                   data + y * row_bytes,
                   row_bytes);
    }
    hr = IDirect3DTexture9_UnlockRect(sys, 0u);
    if (FAILED(hr)) goto done;
    hr = IDirect3DDevice9_UpdateTexture(dev,
                                        (IDirect3DBaseTexture9 *)sys,
                                        (IDirect3DBaseTexture9 *)gpu);
    if (SUCCEEDED(hr)) {
        *out_gpu = gpu;
        gpu = NULL;
    }
done:
    if (gpu) IDirect3DTexture9_Release(gpu);
    if (sys) IDirect3DTexture9_Release(sys);
    return hr;
}

static HRESULT fl91_probe_specular(IDirect3DDevice9 *dev,
                                   IDirect3DSurface9 *bb,
                                   IDirect3DSurface9 *sys,
                                   UINT *out_passed) {
    static const D3DVERTEXELEMENT9 decl[] = {
        {0,  0, D3DDECLTYPE_FLOAT4,   0, D3DDECLUSAGE_POSITION, 0},
        {0, 16, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR,    0},
        {0, 20, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR,    1},
        D3DDECL_END()
    };
    static const DWORD spec_vs[] = {
        0xFFFE0200u,                           /* vs_2_0 */
        0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
        0x0200001Fu, 0x8000000Au, 0x900F0001u, /* dcl_color0 v1 */
        0x0200001Fu, 0x8001000Au, 0x900F0002u, /* dcl_color1 v2 */
        0x02000001u, 0xC00F0000u, 0x90E40000u, /* mov oPos, v0 */
        0x02000001u, 0xD00F0000u, 0x90E40001u, /* mov oD0, v1 */
        0x02000001u, 0xD00F0001u, 0x90E40002u, /* mov oD1, v2 */
        0x0000FFFFu
    };
    static const DWORD spec_ps[] = {
        0xFFFF0200u,                           /* ps_2_0 */
        0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl v0 */
        0x0200001Fu, 0x80000000u, 0x900F0001u, /* dcl v1 */
        0x02000001u, 0x800F0000u, 0x90E40000u, /* mov r0, v0 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x90E40001u, /* add r0, r0, v1 */
        0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
        0x0000FFFFu
    };
    struct { float x, y, z, rhw; DWORD diff, spec; } ffq[4], shvq[4];
    IDirect3DVertexDeclaration9 *vd = NULL;
    IDirect3DVertexShader9 *vs = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    HRESULT first_err = S_OK, hr;
    UINT passed = 0u;
    g_step = "fl91_spec";

    /* 1a: Fixed-function D3DRS_SPECULARENABLE + Gouraud interpolation across X. */
    for (UINT j = 0u; j < 4u; ++j) {
        ffq[j].x = (j & 1u) ? 127.5f : -0.5f;
        ffq[j].y = (j & 2u) ? 127.5f : -0.5f;
        ffq[j].z = 0.5f;
        ffq[j].rhw = 1.0f;
        ffq[j].diff = 0xFF203040u;
        ffq[j].spec = (j & 1u) ? 0xFF90A0B0u : 0xFF102030u;
    }
    fl91_reset_states(dev);
    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetRenderState(dev, D3DRS_SPECULARENABLE, TRUE);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetRenderState(dev, D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_BeginScene(dev);
    if (SUCCEEDED(hr)) {
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, ffq, sizeof(ffq[0]));
        {
            HRESULT end = IDirect3DDevice9_EndScene(dev);
            if (SUCCEEDED(hr)) hr = end;
        }
    }
    if (SUCCEEDED(hr)) hr = fl91_readback(dev, bb, sys);
    if (SUCCEEDED(hr)) {
        if (fl91_region_match(4u, 8u, 5u, 120u, 53u, 85u, 117u, 3u) &&
            fl91_region_match(64u, 8u, 65u, 120u, 113u, 145u, 177u, 3u) &&
            fl91_region_match(123u, 8u, 124u, 120u, 172u, 204u, 236u, 3u))
            ++passed;
    } else if (SUCCEEDED(first_err)) {
        first_err = hr;
    }

    /* 1b: Programmable vs_2_0 oD1 -> ps_2_0 v1 (dcl v1). */
    for (UINT j = 0u; j < 4u; ++j) {
        shvq[j].x = (j & 1u) ? 1.0f : -1.0f;
        shvq[j].y = (j & 2u) ? -1.0f : 1.0f;
        shvq[j].z = 0.5f;
        shvq[j].rhw = 1.0f;
        shvq[j].diff = 0xFF182838u;
        shvq[j].spec = 0xFF886848u;
    }
    fl91_reset_states(dev);
    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreateVertexDeclaration(dev, decl, &vd);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreateVertexShader(dev, spec_vs, &vs);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreatePixelShader(dev, spec_ps, &ps);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetVertexDeclaration(dev, vd);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetVertexShader(dev, vs);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShader(dev, ps);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_BeginScene(dev);
    if (SUCCEEDED(hr)) {
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, shvq, sizeof(shvq[0]));
        {
            HRESULT end = IDirect3DDevice9_EndScene(dev);
            if (SUCCEEDED(hr)) hr = end;
        }
    }
    if (SUCCEEDED(hr)) hr = fl91_readback(dev, bb, sys);
    if (SUCCEEDED(hr)) {
        if (fl91_region_match(0u, 0u, 128u, 128u, 0xA0u, 0x90u, 0x80u, 1u))
            ++passed;
    } else if (SUCCEEDED(first_err)) {
        first_err = hr;
    }

    fl91_reset_states(dev);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (vs) IDirect3DVertexShader9_Release(vs);
    if (vd) IDirect3DVertexDeclaration9_Release(vd);
    *out_passed = passed;
    return first_err;
}

static HRESULT fl91_probe_mipmap(IDirect3DDevice9 *dev,
                                 IDirect3DSurface9 *bb,
                                 IDirect3DSurface9 *sys,
                                 IDirect3DPixelShader9 *tex2d_ps,
                                 UINT *out_passed) {
    static const DWORD mip_colors[3] = { 0xFFE02020u, 0xFF20E020u, 0xFF2040E0u };
    static const float uv_spans[3]   = { 4.0f, 16.0f, 32.0f };
    struct { float x, y, z, rhw, u, v; } quad[4];
    IDirect3DTexture9 *t_sys = NULL, *t_gpu = NULL;
    HRESULT hr;
    UINT passed = 0u;
    g_step = "fl91_mip";

    VERIFY_DRAW(IDirect3DDevice9_CreateTexture(dev, 4u, 4u, 3u, 0u, D3DFMT_A8R8G8B8,
                                               D3DPOOL_SYSTEMMEM, &t_sys, NULL));
    VERIFY_DRAW(IDirect3DDevice9_CreateTexture(dev, 4u, 4u, 3u, 0u, D3DFMT_A8R8G8B8,
                                               D3DPOOL_DEFAULT, &t_gpu, NULL));
    for (UINT lvl = 0u; lvl < 3u; ++lvl) {
        D3DLOCKED_RECT lr;
        UINT dim = 4u >> lvl;
        VERIFY_DRAW(IDirect3DTexture9_LockRect(t_sys, lvl, &lr, NULL, 0u));
        if (!lr.pBits || lr.Pitch < (INT)(dim * 4u)) {
            IDirect3DTexture9_UnlockRect(t_sys, lvl);
            hr = E_FAIL;
            goto cleanup;
        }
        for (UINT y = 0u; y < dim; ++y) {
            DWORD *row = (DWORD *)((BYTE *)lr.pBits + y * (UINT)lr.Pitch);
            for (UINT x = 0u; x < dim; ++x) row[x] = mip_colors[lvl];
        }
        VERIFY_DRAW(IDirect3DTexture9_UnlockRect(t_sys, lvl));
    }
    VERIFY_DRAW(IDirect3DDevice9_UpdateTexture(dev,
                                               (IDirect3DBaseTexture9 *)t_sys,
                                               (IDirect3DBaseTexture9 *)t_gpu));
    fl91_reset_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1));
    VERIFY_DRAW(IDirect3DDevice9_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)t_gpu));
    VERIFY_DRAW(IDirect3DDevice9_SetSamplerState(dev, 0u, D3DSAMP_MINFILTER, D3DTEXF_POINT));
    VERIFY_DRAW(IDirect3DDevice9_SetSamplerState(dev, 0u, D3DSAMP_MAGFILTER, D3DTEXF_POINT));
    VERIFY_DRAW(IDirect3DDevice9_SetSamplerState(dev, 0u, D3DSAMP_MIPFILTER, D3DTEXF_POINT));
    VERIFY_DRAW(IDirect3DDevice9_SetSamplerState(dev, 0u, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP));
    VERIFY_DRAW(IDirect3DDevice9_SetSamplerState(dev, 0u, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP));
    VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, tex2d_ps));
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    for (UINT m = 0u; m < 3u; ++m) {
        float x0 = (float)(m * 32u) - 0.5f;
        float x1 = x0 + 32.0f;
        for (UINT j = 0u; j < 4u; ++j) {
            quad[j].x = (j & 1u) ? x1 : x0;
            quad[j].y = (j & 2u) ? 31.5f : -0.5f;
            quad[j].z = 0.5f;
            quad[j].rhw = 1.0f;
            quad[j].u = (j & 1u) ? uv_spans[m] : 0.0f;
            quad[j].v = (j & 2u) ? uv_spans[m] : 0.0f;
        }
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, quad, sizeof(quad[0]));
        if (FAILED(hr)) break;
    }
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) hr = fl91_readback(dev, bb, sys);
    if (SUCCEEDED(hr)) {
        for (UINT m = 0u; m < 3u; ++m) {
            DWORD c = mip_colors[m];
            if (fl91_region_match(m * 32u + 2u, 2u, m * 32u + 30u, 30u,
                                  (c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, 0u))
                ++passed;
        }
    }
cleanup:
    fl91_reset_states(dev);
    if (t_gpu) IDirect3DTexture9_Release(t_gpu);
    if (t_sys) IDirect3DTexture9_Release(t_sys);
    *out_passed = passed;
    return hr;
}

static HRESULT fl91_probe_cubemap(IDirect3DDevice9 *dev,
                                  IDirect3DSurface9 *bb,
                                  IDirect3DSurface9 *sys,
                                  UINT *out_passed) {
    static const DWORD cube_ps_code[] = {
        0xFFFF0200u,                           /* ps_2_0 */
        0x0200001Fu, 0x80000000u, 0xB0070000u, /* dcl t0.xyz */
        0x0200001Fu, 0x98000000u, 0xA00F0800u, /* dcl_cube s0 */
        0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
        0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
        0x0000FFFFu
    };
    static const DWORD face_colors[6] = {
        0xFFE02020u, 0xFF20E020u, 0xFF2040E0u,
        0xFFE0E020u, 0xFFE020E0u, 0xFF20E0E0u
    };
    static const float dirs[6][3] = {
        { 1.0f,  0.0f,  0.0f}, {-1.0f,  0.0f,  0.0f},
        { 0.0f,  1.0f,  0.0f}, { 0.0f, -1.0f,  0.0f},
        { 0.0f,  0.0f,  1.0f}, { 0.0f,  0.0f, -1.0f}
    };
    struct { float x, y, z, rhw, u, v, w; } quad[4];
    IDirect3DCubeTexture9 *c_sys = NULL, *c_gpu = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    HRESULT hr;
    UINT passed = 0u;
    g_step = "fl91_cube";

    VERIFY_DRAW(IDirect3DDevice9_CreateCubeTexture(dev, 2u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                   D3DPOOL_SYSTEMMEM, &c_sys, NULL));
    VERIFY_DRAW(IDirect3DDevice9_CreateCubeTexture(dev, 2u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                   D3DPOOL_DEFAULT, &c_gpu, NULL));
    for (UINT f = 0u; f < 6u; ++f) {
        D3DLOCKED_RECT lr;
        VERIFY_DRAW(IDirect3DCubeTexture9_LockRect(c_sys, (D3DCUBEMAP_FACES)f, 0u, &lr, NULL, 0u));
        if (!lr.pBits || lr.Pitch < 8) {
            IDirect3DCubeTexture9_UnlockRect(c_sys, (D3DCUBEMAP_FACES)f, 0u);
            hr = E_FAIL;
            goto cleanup;
        }
        for (UINT y = 0u; y < 2u; ++y) {
            DWORD *row = (DWORD *)((BYTE *)lr.pBits + y * (UINT)lr.Pitch);
            row[0] = face_colors[f];
            row[1] = face_colors[f];
        }
        VERIFY_DRAW(IDirect3DCubeTexture9_UnlockRect(c_sys, (D3DCUBEMAP_FACES)f, 0u));
    }
    VERIFY_DRAW(IDirect3DDevice9_UpdateTexture(dev,
                                               (IDirect3DBaseTexture9 *)c_sys,
                                               (IDirect3DBaseTexture9 *)c_gpu));
    VERIFY_DRAW(IDirect3DDevice9_CreatePixelShader(dev, cube_ps_code, &ps));
    fl91_reset_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE3(0)));
    VERIFY_DRAW(IDirect3DDevice9_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)c_gpu));
    VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, ps));
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    for (UINT f = 0u; f < 6u; ++f) {
        float x0 = (float)(f * 20u) - 0.5f;
        float x1 = x0 + 16.0f;
        for (UINT j = 0u; j < 4u; ++j) {
            quad[j].x = (j & 1u) ? x1 : x0;
            quad[j].y = (j & 2u) ? 15.5f : -0.5f;
            quad[j].z = 0.5f;
            quad[j].rhw = 1.0f;
            quad[j].u = dirs[f][0];
            quad[j].v = dirs[f][1];
            quad[j].w = dirs[f][2];
        }
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, quad, sizeof(quad[0]));
        if (FAILED(hr)) break;
    }
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) hr = fl91_readback(dev, bb, sys);
    if (SUCCEEDED(hr)) {
        for (UINT f = 0u; f < 6u; ++f) {
            DWORD c = face_colors[f];
            if (fl91_region_match(f * 20u + 2u, 2u, f * 20u + 14u, 14u,
                                  (c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, 0u))
                ++passed;
        }
    }
cleanup:
    fl91_reset_states(dev);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (c_gpu) IDirect3DCubeTexture9_Release(c_gpu);
    if (c_sys) IDirect3DCubeTexture9_Release(c_sys);
    *out_passed = passed;
    return hr;
}

static HRESULT fl91_probe_volume(IDirect3DDevice9 *dev,
                                 IDirect3DSurface9 *bb,
                                 IDirect3DSurface9 *sys,
                                 UINT *out_passed) {
    static const DWORD vol_ps_code[] = {
        0xFFFF0200u,                           /* ps_2_0 */
        0x0200001Fu, 0x80000000u, 0xB0070000u, /* dcl t0.xyz */
        0x0200001Fu, 0xA0000000u, 0xA00F0800u, /* dcl_volume s0 */
        0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
        0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
        0x0000FFFFu
    };
    static const DWORD slice_colors[4] = {
        0xFFE03030u, 0xFF30E030u, 0xFF3060E0u, 0xFFE0A030u
    };
    static const float w_coords[4] = { 0.125f, 0.375f, 0.625f, 0.875f };
    struct { float x, y, z, rhw, u, v, w; } quad[4];
    IDirect3DVolumeTexture9 *v_sys = NULL, *v_gpu = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    D3DLOCKED_BOX lb;
    HRESULT hr;
    UINT passed = 0u;
    g_step = "fl91_vol";

    VERIFY_DRAW(IDirect3DDevice9_CreateVolumeTexture(dev, 2u, 2u, 4u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                     D3DPOOL_SYSTEMMEM, &v_sys, NULL));
    VERIFY_DRAW(IDirect3DDevice9_CreateVolumeTexture(dev, 2u, 2u, 4u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                     D3DPOOL_DEFAULT, &v_gpu, NULL));
    VERIFY_DRAW(IDirect3DVolumeTexture9_LockBox(v_sys, 0u, &lb, NULL, 0u));
    if (!lb.pBits || lb.RowPitch < 8 || lb.SlicePitch < 16) {
        IDirect3DVolumeTexture9_UnlockBox(v_sys, 0u);
        hr = E_FAIL;
        goto cleanup;
    }
    for (UINT z = 0u; z < 4u; ++z) {
        BYTE *slice = (BYTE *)lb.pBits + z * (UINT)lb.SlicePitch;
        for (UINT y = 0u; y < 2u; ++y) {
            DWORD *row = (DWORD *)(slice + y * (UINT)lb.RowPitch);
            row[0] = slice_colors[z];
            row[1] = slice_colors[z];
        }
    }
    VERIFY_DRAW(IDirect3DVolumeTexture9_UnlockBox(v_sys, 0u));
    VERIFY_DRAW(IDirect3DDevice9_UpdateTexture(dev,
                                               (IDirect3DBaseTexture9 *)v_sys,
                                               (IDirect3DBaseTexture9 *)v_gpu));
    VERIFY_DRAW(IDirect3DDevice9_CreatePixelShader(dev, vol_ps_code, &ps));
    fl91_reset_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE3(0)));
    VERIFY_DRAW(IDirect3DDevice9_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)v_gpu));
    VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, ps));
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    for (UINT z = 0u; z < 4u; ++z) {
        float x0 = (float)(z * 24u) - 0.5f;
        float x1 = x0 + 20.0f;
        for (UINT j = 0u; j < 4u; ++j) {
            quad[j].x = (j & 1u) ? x1 : x0;
            quad[j].y = (j & 2u) ? 19.5f : -0.5f;
            quad[j].z = 0.5f;
            quad[j].rhw = 1.0f;
            quad[j].u = 0.5f;
            quad[j].v = 0.5f;
            quad[j].w = w_coords[z];
        }
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, quad, sizeof(quad[0]));
        if (FAILED(hr)) break;
    }
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) hr = fl91_readback(dev, bb, sys);
    if (SUCCEEDED(hr)) {
        for (UINT z = 0u; z < 4u; ++z) {
            DWORD c = slice_colors[z];
            if (fl91_region_match(z * 24u + 2u, 2u, z * 24u + 18u, 18u,
                                  (c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, 0u))
                ++passed;
        }
    }
cleanup:
    fl91_reset_states(dev);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (v_gpu) IDirect3DVolumeTexture9_Release(v_gpu);
    if (v_sys) IDirect3DVolumeTexture9_Release(v_sys);
    *out_passed = passed;
    return hr;
}

static HRESULT fl91_probe_sm1(IDirect3DDevice9 *dev,
                              IDirect3DSurface9 *bb,
                              IDirect3DSurface9 *sys,
                              UINT *out_matched) {
    static const D3DVERTEXELEMENT9 decl[] = {
        {0,  0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0},
        {0, 16, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0},
        D3DDECL_END()
    };
    static const DWORD sm1_vs[] = {
        0xFFFE0101u,                           /* vs_1_1 */
        0x0000001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
        0x0000001Fu, 0x80000005u, 0x900F0001u, /* dcl_texcoord v1 */
        0x00000001u, 0xC00F0000u, 0x90E40000u, /* mov oPos, v0 */
        0x00000001u, 0xE00F0000u, 0x90E40001u, /* mov oT0, v1 */
        0x0000FFFFu
    };
    static const DWORD sm1_ps[] = {
        0xFFFF0101u,                           /* ps_1_1 */
        0x00000042u, 0xB00F0000u,              /* tex t0 */
        0x00000001u, 0x800F0000u, 0xB0E40000u, /* mov r0, t0 */
        0x0000FFFFu
    };
    struct { float x, y, z, w, u, v; } quad[4];
    IDirect3DVertexDeclaration9 *vd = NULL;
    IDirect3DVertexShader9 *vs = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    IDirect3DTexture9 *tex = NULL;
    D3DLOCKED_RECT lr;
    HRESULT hr;
    UINT matched = 0u;
    g_step = "fl91_sm1";

    for (UINT j = 0u; j < 4u; ++j) {
        quad[j].x = (j & 1u) ? 1.0f : -1.0f;
        quad[j].y = (j & 2u) ? -1.0f : 1.0f;
        quad[j].z = 0.5f;
        quad[j].w = 1.0f;
        quad[j].u = (j & 1u) ? 1.0f : 0.0f;
        quad[j].v = 0.5f;
    }
    VERIFY_DRAW(IDirect3DDevice9_CreateTexture(dev, 2u, 1u, 1u, D3DUSAGE_DYNAMIC,
                                               D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, NULL));
    VERIFY_DRAW(IDirect3DTexture9_LockRect(tex, 0u, &lr, NULL, D3DLOCK_DISCARD));
    if (!lr.pBits || lr.Pitch < 8) {
        IDirect3DTexture9_UnlockRect(tex, 0u);
        hr = E_FAIL;
        goto cleanup;
    }
    ((DWORD *)lr.pBits)[0] = 0xFF304080u;
    ((DWORD *)lr.pBits)[1] = 0xFF508020u;
    VERIFY_DRAW(IDirect3DTexture9_UnlockRect(tex, 0u));
    VERIFY_DRAW(IDirect3DDevice9_CreateVertexDeclaration(dev, decl, &vd));
    VERIFY_DRAW(IDirect3DDevice9_CreateVertexShader(dev, sm1_vs, &vs));
    VERIFY_DRAW(IDirect3DDevice9_CreatePixelShader(dev, sm1_ps, &ps));
    fl91_reset_states(dev);
    VERIFY_DRAW(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0));
    VERIFY_DRAW(IDirect3DDevice9_SetVertexDeclaration(dev, vd));
    VERIFY_DRAW(IDirect3DDevice9_SetVertexShader(dev, vs));
    VERIFY_DRAW(IDirect3DDevice9_SetPixelShader(dev, ps));
    VERIFY_DRAW(IDirect3DDevice9_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex));
    VERIFY_DRAW(IDirect3DDevice9_BeginScene(dev));
    hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, quad, sizeof(quad[0]));
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    if (SUCCEEDED(hr)) hr = fl91_readback(dev, bb, sys);
    if (SUCCEEDED(hr)) {
        for (UINT y = 0u; y < 128u; ++y) {
            const DWORD *row = g_fl91_fb + y * 128u;
            for (UINT x = 0u; x < 128u; ++x) {
                DWORD want = (x < 64u) ? 0x304080u : 0x508020u;
                if (((row[x] ^ want) & 0x00FFFFFFu) == 0u) ++matched;
            }
        }
    }
cleanup:
    fl91_reset_states(dev);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (vs) IDirect3DVertexShader9_Release(vs);
    if (vd) IDirect3DVertexDeclaration9_Release(vd);
    if (tex) IDirect3DTexture9_Release(tex);
    *out_matched = matched;
    return hr;
}

static int fl91_gamma_equal(const D3DGAMMARAMP *a, const D3DGAMMARAMP *b) {
    for (UINT i = 0u; i < 256u; ++i) {
        if (a->red[i] != b->red[i] || a->green[i] != b->green[i] || a->blue[i] != b->blue[i])
            return 0;
    }
    return 1;
}

static HRESULT fl91_probe_gamma(IDirect3DDevice9 *dev, UINT *out_ok) {
    HRESULT hr;
    int d3d_ok = 0, gdi_ok = 0;
    *out_ok = 0u;
    g_step = "fl91_gamma";

    zero_bytes(&g_fl91_caps, sizeof(g_fl91_caps));
    hr = IDirect3DDevice9_GetDeviceCaps(dev, &g_fl91_caps);
    if (FAILED(hr)) return hr;
    if ((g_fl91_caps.Caps2 & D3DCAPS2_FULLSCREENGAMMA) == 0u)
        return S_OK;

    /* Smooth strictly-monotonic custom LUT within 0.8% of identity so both
     * D3D9 and Windows GDI/ICM gamma sanity checks accept it cleanly. */
    for (UINT i = 0u; i < 256u; ++i) {
        UINT base = i * 256u;
        UINT delta = (i < 128u ? i : (255u - i)) * 4u;
        g_fl91_gamma_custom.red[i]   = (WORD)(base + delta);
        g_fl91_gamma_custom.green[i] = (WORD)base;
        g_fl91_gamma_custom.blue[i]  = (WORD)(base - delta);
    }

    zero_bytes(&g_fl91_gamma_orig, sizeof(g_fl91_gamma_orig));
    IDirect3DDevice9_GetGammaRamp(dev, 0u, &g_fl91_gamma_orig);
    IDirect3DDevice9_SetGammaRamp(dev, 0u, D3DSGR_NO_CALIBRATION, &g_fl91_gamma_custom);
    zero_bytes(&g_fl91_gamma_rb, sizeof(g_fl91_gamma_rb));
    IDirect3DDevice9_GetGammaRamp(dev, 0u, &g_fl91_gamma_rb);
    if (g_fl91_gamma_orig.green[255] == 0u) {
        for (UINT i = 0u; i < 256u; ++i) {
            WORD v = (WORD)(i * 256u);
            g_fl91_gamma_orig.red[i] = v;
            g_fl91_gamma_orig.green[i] = v;
            g_fl91_gamma_orig.blue[i] = v;
        }
    }
    IDirect3DDevice9_SetGammaRamp(dev, 0u, D3DSGR_NO_CALIBRATION, &g_fl91_gamma_orig);
    d3d_ok = fl91_gamma_equal(&g_fl91_gamma_rb, &g_fl91_gamma_custom);

    /* Also exercise the WDDM KMD G7UpdateActiveVidPnPresentPath LUT path via GDI. */
    {
        HDC hdc = g_ctx.primary_dev[0]
                  ? CreateDCW(L"DISPLAY", g_ctx.primary_dev, NULL, NULL)
                  : NULL;
        if (hdc) {
            zero_bytes(&g_fl91_gamma_orig, sizeof(g_fl91_gamma_orig));
            if (GetDeviceGammaRamp(hdc, &g_fl91_gamma_orig)) {
                if (SetDeviceGammaRamp(hdc, &g_fl91_gamma_custom)) {
                    zero_bytes(&g_fl91_gamma_rb, sizeof(g_fl91_gamma_rb));
                    if (GetDeviceGammaRamp(hdc, &g_fl91_gamma_rb))
                        gdi_ok = fl91_gamma_equal(&g_fl91_gamma_rb, &g_fl91_gamma_custom);
                    SetDeviceGammaRamp(hdc, &g_fl91_gamma_orig);
                }
            }
            DeleteDC(hdc);
        }
    }

    *out_ok = (d3d_ok || gdi_ok) ? 1u : 0u;
    return S_OK;
}

static void verify_fl91_caps(IDirect3DDevice9 *dev) {
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    IDirect3DPixelShader9 *tex2d_ps = NULL;
    HRESULT hr = S_OK, sub_hr;
    UINT spec = 0u, mip = 0u, cube = 0u, vol = 0u, sm1 = 0u, gamma = 0u;

    hr = fl91_init_readback(dev, &bb, &sys);
    if (SUCCEEDED(hr)) {
        hr = IDirect3DDevice9_CreatePixelShader(dev, g_fl91_tex2d_ps, &tex2d_ps);
    }
    if (SUCCEEDED(hr)) {
        sub_hr = fl91_probe_specular(dev, bb, sys, &spec);
        if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;

        sub_hr = fl91_probe_mipmap(dev, bb, sys, tex2d_ps, &mip);
        if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;

        sub_hr = fl91_probe_cubemap(dev, bb, sys, &cube);
        if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;

        sub_hr = fl91_probe_volume(dev, bb, sys, &vol);
        if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;

        sub_hr = fl91_probe_sm1(dev, bb, sys, &sm1);
        if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;

        sub_hr = fl91_probe_gamma(dev, &gamma);
        if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;
    }
    if (SUCCEEDED(hr) &&
        (spec != 2u || mip != 3u || cube != 6u || vol != 4u || sm1 != 16384u || gamma != 1u)) {
        hr = E_FAIL;
    }
    if (tex2d_ps) IDirect3DPixelShader9_Release(tex2d_ps);
    if (sys) IDirect3DSurface9_Release(sys);
    if (bb) IDirect3DSurface9_Release(bb);

    lb_reset("fl91_caps");
    lb_kv_hex("hr", (DWORD)hr);
    lb_key("spec"); lb_u64((uint64_t)spec); lb_puts("/2");
    lb_key("mip");  lb_u64((uint64_t)mip);  lb_puts("/3");
    lb_key("cube"); lb_u64((uint64_t)cube); lb_puts("/6");
    lb_key("vol");  lb_u64((uint64_t)vol);  lb_puts("/4");
    lb_kv_u32("sm1", sm1);
    lb_kv_u32("gamma", gamma);
    lb_emit();
}

static HRESULT fl91_draw_fmt_check(IDirect3DDevice9 *dev,
                                   IDirect3DSurface9 *bb,
                                   IDirect3DSurface9 *sys,
                                   IDirect3DTexture9 *tex,
                                   IDirect3DPixelShader9 *ps_left,
                                   IDirect3DPixelShader9 *ps_right,
                                   UINT lr_r, UINT lr_g, UINT lr_b,
                                   UINT rr_r, UINT rr_g, UINT rr_b,
                                   UINT tol,
                                   UINT *out_ok) {
    struct { float x, y, z, rhw, u, v; } quad[4];
    HRESULT hr;
    *out_ok = 0u;

    fl91_reset_states(dev);
    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0);
    if (FAILED(hr)) return hr;
    hr = IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
    if (FAILED(hr)) return hr;
    hr = IDirect3DDevice9_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex);
    if (FAILED(hr)) return hr;
    hr = IDirect3DDevice9_BeginScene(dev);
    if (FAILED(hr)) return hr;

    for (UINT half = 0u; half < (ps_right ? 2u : 1u); ++half) {
        float x0 = half ? 63.5f : -0.5f;
        float x1 = (ps_right && !half) ? 63.5f : 127.5f;
        hr = IDirect3DDevice9_SetPixelShader(dev, half ? ps_right : ps_left);
        if (FAILED(hr)) break;
        for (UINT j = 0u; j < 4u; ++j) {
            quad[j].x = (j & 1u) ? x1 : x0;
            quad[j].y = (j & 2u) ? 127.5f : -0.5f;
            quad[j].z = 0.5f;
            quad[j].rhw = 1.0f;
            quad[j].u = (j & 1u) ? 1.0f : 0.0f;
            quad[j].v = (j & 2u) ? 1.0f : 0.0f;
        }
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u, quad, sizeof(quad[0]));
        if (FAILED(hr)) break;
    }
    {
        HRESULT end = IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(hr)) hr = end;
    }
    fl91_reset_states(dev);
    if (FAILED(hr)) return hr;
    hr = fl91_readback(dev, bb, sys);
    if (FAILED(hr)) return hr;

    if (ps_right) {
        if (fl91_region_match(8u, 8u, 56u, 120u, lr_r, lr_g, lr_b, tol) &&
            fl91_region_match(72u, 8u, 120u, 120u, rr_r, rr_g, rr_b, tol))
            *out_ok = 1u;
    } else {
        if (fl91_region_match(8u, 8u, 120u, 120u, lr_r, lr_g, lr_b, tol))
            *out_ok = 1u;
    }
    return S_OK;
}

static void verify_fl91_fmts(IDirect3DDevice9 *dev) {
    /* Constant 2x2 uncompressed payloads and 4x4 DXT1/2/4 blocks. */
    static const BYTE data_l8[4] = { 0x94u, 0x94u, 0x94u, 0x94u };
    static const BYTE data_a8[4] = { 0xA8u, 0xA8u, 0xA8u, 0xA8u };
    /* V8U8: (-128 -> -1.0 -> 0, +64 -> +0.504 -> 192, B=1.0 -> 255) after 0.5x+0.5 */
    static const BYTE data_v8u8[8] = {
        0x80u, 0x40u, 0x80u, 0x40u,
        0x80u, 0x40u, 0x80u, 0x40u
    };
    /* Q8W8V8U8: (-128, 0, +127, -64) -> RGB (0, 128, 255), A (63) after 0.5x+0.5 */
    static const BYTE data_q8[16] = {
        0x80u, 0x00u, 0x7Fu, 0xC0u,  0x80u, 0x00u, 0x7Fu, 0xC0u,
        0x80u, 0x00u, 0x7Fu, 0xC0u,  0x80u, 0x00u, 0x7Fu, 0xC0u
    };
    /* V16U16: (-32768, +16384) -> RGB (0, 191, 255) after 0.5x+0.5 */
    static const BYTE data_v16[16] = {
        0x00u, 0x80u, 0x00u, 0x40u,  0x00u, 0x80u, 0x00u, 0x40u,
        0x00u, 0x80u, 0x00u, 0x40u,  0x00u, 0x80u, 0x00u, 0x40u
    };
    /* DXT1 (4-color c0=Red > c1=Green, idx=2 everywhere -> (170, 85, 0)) */
    static const BYTE data_dxt1[8] = {
        0x00u, 0xF8u, 0xE0u, 0x07u, 0xAAu, 0xAAu, 0xAAu, 0xAAu
    };
    /* DXT2 (explicit 4-bit alpha=10 -> 170; color c0=Blue, c1=Red, idx=3 -> (170, 0, 85)) */
    static const BYTE data_dxt2[16] = {
        0xAAu, 0xAAu, 0xAAu, 0xAAu, 0xAAu, 0xAAu, 0xAAu, 0xAAu,
        0x1Fu, 0x00u, 0x00u, 0xF8u, 0xFFu, 0xFFu, 0xFFu, 0xFFu
    };
    /* DXT4 (8-value alpha a0=210, a1=70, code=3 -> 170; color c0=Green, c1=Blue, idx=2 -> (0, 170, 85)) */
    static const BYTE data_dxt4[16] = {
        0xD2u, 0x46u, 0xDBu, 0xB6u, 0x6Du, 0xDBu, 0xB6u, 0x6Du,
        0xE0u, 0x07u, 0x1Fu, 0x00u, 0xAAu, 0xAAu, 0xAAu, 0xAAu
    };
    static const struct {
        D3DFORMAT fmt;
        UINT w, h, row_bytes, row_count;
        const BYTE *data;
        UINT mode; /* 0=rgb, 1=rgb+alpha, 2=snorm, 3=snorm+alpha */
        UINT lr_r, lr_g, lr_b, rr_r, rr_g, rr_b, tol;
    } cases[8] = {
        { D3DFMT_L8,       2u, 2u,  2u, 2u, data_l8,   0u, 148u, 148u, 148u,   0u,   0u,   0u, 0u },
        { D3DFMT_A8,       2u, 2u,  2u, 2u, data_a8,   1u,   0u,   0u,   0u, 168u, 168u, 168u, 0u },
        { D3DFMT_V8U8,     2u, 2u,  4u, 2u, data_v8u8, 2u,   0u, 192u, 255u,   0u,   0u,   0u, 1u },
        { D3DFMT_Q8W8V8U8, 2u, 2u,  8u, 2u, data_q8,   3u,   0u, 128u, 255u,  63u,  63u,  63u, 1u },
        { D3DFMT_V16U16,   2u, 2u,  8u, 2u, data_v16,  2u,   0u, 191u, 255u,   0u,   0u,   0u, 1u },
        { D3DFMT_DXT1,     4u, 4u,  8u, 1u, data_dxt1, 0u, 170u,  85u,   0u,   0u,   0u,   0u, 1u },
        { D3DFMT_DXT2,     4u, 4u, 16u, 1u, data_dxt2, 1u, 170u,   0u,  85u, 170u, 170u, 170u, 1u },
        { D3DFMT_DXT4,     4u, 4u, 16u, 1u, data_dxt4, 1u,   0u, 170u,  85u, 170u, 170u, 170u, 1u }
    };
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    IDirect3DPixelShader9 *ps_rgb = NULL, *ps_a = NULL, *ps_sn = NULL, *ps_sna = NULL;
    UINT ok[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    UINT srgb = 0u;
    HRESULT hr = S_OK, sub_hr;

    g_step = "fl91_fmts";
    hr = fl91_init_readback(dev, &bb, &sys);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreatePixelShader(dev, g_fl91_tex2d_ps, &ps_rgb);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreatePixelShader(dev, g_fl91_tex2d_a_ps, &ps_a);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreatePixelShader(dev, g_fl91_snorm_ps, &ps_sn);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreatePixelShader(dev, g_fl91_snorm_a_ps, &ps_sna);

    if (SUCCEEDED(hr)) {
        for (UINT i = 0u; i < 8u; ++i) {
            IDirect3DTexture9 *tex = NULL;
            sub_hr = fl91_upload_2d_tex(dev, cases[i].w, cases[i].h, cases[i].fmt,
                                        cases[i].data, cases[i].row_bytes, cases[i].row_count,
                                        &tex);
            if (SUCCEEDED(sub_hr)) {
                IDirect3DPixelShader9 *pl = (cases[i].mode >= 2u) ? ps_sn : ps_rgb;
                IDirect3DPixelShader9 *pr = (cases[i].mode == 1u) ? ps_a :
                                            (cases[i].mode == 3u) ? ps_sna : NULL;
                sub_hr = fl91_draw_fmt_check(dev, bb, sys, tex, pl, pr,
                                             cases[i].lr_r, cases[i].lr_g, cases[i].lr_b,
                                             cases[i].rr_r, cases[i].rr_g, cases[i].rr_b,
                                             cases[i].tol, &ok[i]);
                IDirect3DTexture9_Release(tex);
            }
            if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;
        }

        /* sRGB read (0x80 -> ~0x37) and sRGB write (0x37 -> ~0x80). */
        g_step = "fl91_srgb";
        for (UINT pass = 0u; pass < 2u; ++pass) {
            struct { float x, y, z, rhw, u, v; } quad[4];
            IDirect3DTexture9 *tex = NULL;
            D3DLOCKED_RECT lr;
            DWORD fill = pass ? 0xFF373737u : 0xFF808080u;
            UINT want = pass ? 0x80u : 0x37u;

            sub_hr = IDirect3DDevice9_CreateTexture(dev, 2u, 2u, 1u, D3DUSAGE_DYNAMIC,
                                                    D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, NULL);
            if (SUCCEEDED(sub_hr)) {
                sub_hr = IDirect3DTexture9_LockRect(tex, 0u, &lr, NULL, D3DLOCK_DISCARD);
                if (SUCCEEDED(sub_hr)) {
                    if (!lr.pBits || lr.Pitch < 8) {
                        IDirect3DTexture9_UnlockRect(tex, 0u);
                        sub_hr = E_FAIL;
                    } else {
                        for (UINT y = 0u; y < 2u; ++y) {
                            DWORD *row = (DWORD *)((BYTE *)lr.pBits + y * (UINT)lr.Pitch);
                            row[0] = fill;
                            row[1] = fill;
                        }
                        sub_hr = IDirect3DTexture9_UnlockRect(tex, 0u);
                    }
                }
            }
            if (SUCCEEDED(sub_hr)) {
                for (UINT j = 0u; j < 4u; ++j) {
                    quad[j].x = (j & 1u) ? 127.5f : -0.5f;
                    quad[j].y = (j & 2u) ? 127.5f : -0.5f;
                    quad[j].z = 0.5f;
                    quad[j].rhw = 1.0f;
                    quad[j].u = (j & 1u) ? 1.0f : 0.0f;
                    quad[j].v = (j & 2u) ? 1.0f : 0.0f;
                }
                fl91_reset_states(dev);
                sub_hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF040404u, 1.0f, 0);
                if (SUCCEEDED(sub_hr)) sub_hr = IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
                if (SUCCEEDED(sub_hr)) sub_hr = IDirect3DDevice9_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex);
                if (SUCCEEDED(sub_hr)) sub_hr = IDirect3DDevice9_SetPixelShader(dev, ps_rgb);
                if (SUCCEEDED(sub_hr))
                    sub_hr = IDirect3DDevice9_SetSamplerState(dev, 0u, D3DSAMP_SRGBTEXTURE,
                                                              pass ? FALSE : TRUE);
                if (SUCCEEDED(sub_hr))
                    sub_hr = IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE,
                                                             pass ? TRUE : FALSE);
                if (SUCCEEDED(sub_hr)) sub_hr = IDirect3DDevice9_BeginScene(dev);
                if (SUCCEEDED(sub_hr)) {
                    sub_hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2u,
                                                              quad, sizeof(quad[0]));
                    {
                        HRESULT end = IDirect3DDevice9_EndScene(dev);
                        if (SUCCEEDED(sub_hr)) sub_hr = end;
                    }
                }
                fl91_reset_states(dev);
                if (SUCCEEDED(sub_hr)) sub_hr = fl91_readback(dev, bb, sys);
                if (SUCCEEDED(sub_hr) && fl91_region_match(8u, 8u, 120u, 120u, want, want, want, 2u))
                    ++srgb;
            }
            if (tex) IDirect3DTexture9_Release(tex);
            if (FAILED(sub_hr) && SUCCEEDED(hr)) hr = sub_hr;
        }
    }

    if (SUCCEEDED(hr)) {
        UINT sum = 0u;
        for (UINT i = 0u; i < 8u; ++i) sum += ok[i];
        if (sum != 8u || srgb != 2u) hr = E_FAIL;
    }

    if (ps_sna) IDirect3DPixelShader9_Release(ps_sna);
    if (ps_sn)  IDirect3DPixelShader9_Release(ps_sn);
    if (ps_a)   IDirect3DPixelShader9_Release(ps_a);
    if (ps_rgb) IDirect3DPixelShader9_Release(ps_rgb);
    if (sys) IDirect3DSurface9_Release(sys);
    if (bb)  IDirect3DSurface9_Release(bb);

    lb_reset("fl91_fmts");
    lb_kv_hex("hr", (DWORD)hr);
    lb_kv_u32("l8",   ok[0]);
    lb_kv_u32("a8",   ok[1]);
    lb_kv_u32("v8u8", ok[2]);
    lb_kv_u32("q8",   ok[3]);
    lb_kv_u32("v16",  ok[4]);
    lb_kv_u32("dxt1", ok[5]);
    lb_kv_u32("dxt2", ok[6]);
    lb_kv_u32("dxt4", ok[7]);
    lb_key("srgb"); lb_u64((uint64_t)srgb); lb_puts("/2");
    lb_emit();
}
#undef VERIFY_DRAW
