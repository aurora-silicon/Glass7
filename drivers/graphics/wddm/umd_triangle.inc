/* SPDX-License-Identifier: MIT
 * The BSP renders a clipped, opaque flat triangle into a private BGRA
 * surface. The GPU result is returned as a lossless transparent/solid mask.
 * Retain the normal CPU path when this device or geometry isn't eligible. */
#include "triangle.h"

static volatile LONG g7_tri_lock;
static UINT g7_tri_receipt[5] = { (UINT)E_NOTIMPL };

__declspec(dllexport) void APIENTRY G7ReadTriangle(UINT *out) {
    if (!out || InterlockedCompareExchange(&g7_tri_lock, 1, 0)) return;
    umd_copy(out, g7_tri_receipt, sizeof(g7_tri_receipt));
    InterlockedExchange(&g7_tri_lock, 0);
}

static BOOLEAN umd_native_triangle(G7_DEVICE *dev, const G7_RASTER_CTX *rc, const G7_SW_VERT v[3]) {
    const G7_PIPELINE_STATE *st = &dev->state;
    if (!dev->cb.pfnEscapeCb || !dev->adapter || rc->use_tex0 ||
        st->rs[D3DDDIRS_ALPHABLENDENABLE] || st->rs[D3DDDIRS_ALPHATESTENABLE] ||
        (st->rs[D3DDDIRS_COLORWRITEENABLE] & 15u) != 15u ||
        rc->rt_width > G7_TRI_EDGE || rc->rt_height > G7_TRI_EDGE ||
        st->rs[D3DDDIRS_FILLMODE] != D3DFILL_SOLID || st->rs[D3DDDIRS_FOGENABLE])
        return FALSE;
    double area = ((double)v[1].x - v[0].x) * ((double)v[2].y - v[0].y) -
                  ((double)v[1].y - v[0].y) * ((double)v[2].x - v[0].x);
    UINT cull = st->rs[D3DDDIRS_CULLMODE];
    if (area == 0.0 || (cull == D3DCULL_CW && area > 0.0) ||
        (cull == D3DCULL_CCW && area < 0.0)) return FALSE;
    G7_TRIANGLE t;
    umd_zero(&t, sizeof(t));
    t.magic = G7_TRI_ID;
    for (UINT i = 0; i < 3; i++) {
        if (v[i].r != v->r || v[i].g != v->g || v[i].b != v->b || v[i].a != v->a) return FALSE;
        if (st->ps && (v[i].u != v->u || v[i].v != v->v)) return FALSE;
        FLOAT x = v[i].x * 16.0f + 8.0f, y = v[i].y * 16.0f + 8.0f;
        if (!(x >= 0 && y >= 0 && x <= 2048 && y <= 2048) ||
            (FLOAT)(UINT)x != x || (FLOAT)(UINT)y != y) return FALSE;
        t.xy[i] = (UINT)x | ((UINT)y << 16);
    }
    /* D3D9 may synthesize a pixel shader for fixed-function draws. With
     * constant diffuse, no texture or fog, and no destination reads, all
     * shader inputs are invariant. Evaluate once, including discard, then
     * let the GPU render that color. Never shade the readback a second time. */
    G7_RASTER_CTX sample = *rc;
    sample.rt_ptr = (UINT8 *)&t.color;
    sample.rt_width = sample.rt_height = 1;
    sample.rt_pitch = sizeof(t.color);
    sample.rt_is_xrgb = FALSE;
    sample.clip = (RECT){ 0, 0, 1, 1 };
    umd_write_pixel(&sample, st, 0, 0, umd_pack_color(v->r, v->g, v->b, v->a),
                    v->u, v->v, 0.0f);
    if ((t.color >> 24) != 255u) return FALSE;
    D3DDDICB_ESCAPE e;
    umd_zero(&e, sizeof(e));
    e.hDevice = dev->hRTDevice;
    e.hContext = dev->hContext;
    e.Flags.HardwareAccess = 1;
    e.pPrivateDriverData = &t;
    e.PrivateDriverDataSize = sizeof(t);
    HRESULT hr = dev->cb.pfnEscapeCb(dev->adapter->hRTAdapter, &e);
    BOOLEAN ok = hr == S_OK && t.magic == G7_TRI_ID && t.sequence && t.sequence <= G7_TRI_MAX_DRAWS;
    UINT count = 0, hash = 2166136261u;
    if (ok) {
        for (UINT j = 0; j < G7_TRI_WORDS; j++) {
            hash = (hash ^ t.mask[j]) * 16777619u;
            UINT bits = t.mask[j];
            if (!bits) continue;
            for (UINT b = 0; b < 32; b++) {
                if (!(bits & (1u << b))) continue;
                UINT xy = j * 32u + b;
                LONG x = xy % G7_TRI_EDGE, y = xy / G7_TRI_EDGE;
                if (x >= rc->clip.left && x < rc->clip.right &&
                    y >= rc->clip.top && y < rc->clip.bottom) {
                    UINT32 *row = (UINT32 *)(rc->rt_ptr + (SIZE_T)y * rc->rt_pitch);
                    row[x] = t.color;
                }
                count++;
            }
        }
    }
    if (!InterlockedCompareExchange(&g7_tri_lock, 1, 0)) {
        g7_tri_receipt[0] = (UINT)hr;
        g7_tri_receipt[1] = ok ? t.sequence : 0;
        g7_tri_receipt[2] = t.color;
        g7_tri_receipt[3] = count;
        g7_tri_receipt[4] = ok ? hash : 0;
        InterlockedExchange(&g7_tri_lock, 0);
    }
    return ok;
}
