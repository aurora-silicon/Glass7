/* SPDX-License-Identifier: MIT
 * The BSP renders a clipped, opaque flat triangle into a private BGRA
 * surface. The GPU result is returned as a lossless transparent/solid mask.
 * Retain the normal CPU path when this device or geometry isn't eligible. */
#include "triangle.h"
#define G7D3D_PROGRAMS_ONLY
#include "../../../tools/d3dprobe/g7d3d_abi.h"
#undef G7D3D_PROGRAMS_ONLY

static volatile LONG g7_tri_lock;
static UINT g7_tri_receipt[5] = { (UINT)E_NOTIMPL };

__declspec(dllexport) void APIENTRY G7ReadTriangle(UINT *out) {
    if (!out || InterlockedCompareExchange(&g7_tri_lock, 1, 0)) return;
    umd_copy(out, g7_tri_receipt, sizeof(g7_tri_receipt));
    InterlockedExchange(&g7_tri_lock, 0);
}

/* SM2 uses exact binary fractions. Reject any loss of precision at the
 * wire boundary, including non-finite values, before converting to UINT. */
static BOOLEAN umd_tri_rgb(FLOAT r, FLOAT g, FLOAT b, UINT *rgb) {
    FLOAT v[3] = { r * 256.0f, g * 256.0f, b * 256.0f };
    UINT bits = 0;
    for (UINT i = 0; i < 3; ++i) {
        if (!(v[i] >= 0 && v[i] < 256) || (FLOAT)(UINT)v[i] != v[i]) return FALSE;
        bits = (bits << 8) | (UINT)v[i];
    }
    *rgb = bits;
    return TRUE;
}

static BOOLEAN umd_sm2_pair(const G7_PIPELINE_STATE *st, const G7_RASTER_CTX *rc) {
    if ((st->has_viewport && (st->viewport.X || st->viewport.Y ||
         st->viewport.Width != G7_TRI_EDGE || st->viewport.Height != G7_TRI_EDGE)) ||
        rc->rt_width != G7_TRI_EDGE || rc->rt_height != G7_TRI_EDGE ||
        st->vs->words != sizeof(g7d3d_vs20_bytecode) / sizeof(UINT) ||
        !st->ps || st->ps->words != sizeof(g7d3d_ps20_bytecode) / sizeof(UINT))
        return FALSE;
    const FLOAT *scale = st->vs_constants[0];
    if (scale[0] != 0.5f || scale[1] != 0.5f || scale[2] != 1 || scale[3] != 1) return FALSE;
    for (UINT j = 0; j < st->vs->words; ++j)
        if (st->vs->code[j] != g7d3d_vs20_bytecode[j]) return FALSE;
    for (UINT j = 0; j < st->ps->words; ++j)
        if (st->ps->code[j] != g7d3d_ps20_bytecode[j]) return FALSE;
    return TRUE;
}

static void umd_sm2_fallback(G7_SW_VERT *v) {
    v->clip_x *= 0.5f;
    v->clip_y *= 0.5f;
    v->r = umd_clamp01(v->r);
    v->g = umd_clamp01(v->g);
    v->b = umd_clamp01(v->b);
    v->a = umd_clamp01(v->a);
}

static BOOLEAN umd_encode_sm2(const G7_PIPELINE_STATE *st, const G7_SW_VERT v[3],
                              G7_TRI_COMMAND *out) {
    const FLOAT *bias = st->ps_constants[0];
    if (v->a != 1 || bias[3] != 0 ||
        !umd_tri_rgb(v->r, v->g, v->b, &out->diffuse) ||
        !umd_tri_rgb(bias[0], bias[1], bias[2], &out->add)) return FALSE;
    for (UINT i = 0; i < 3; ++i) {
        if (v[i].clip_z != 0 || v[i].clip_w != 1 ||
            v[i].r != v->r || v[i].g != v->g ||
            v[i].b != v->b || v[i].a != 1) return FALSE;
        FLOAT x = v[i].clip_x * 1024.0f, y = v[i].clip_y * 1024.0f;
        if (!(x >= -1024 && x <= 1024 && y >= -1024 && y <= 1024) ||
            (FLOAT)(INT)x != x || (FLOAT)(INT)y != y) return FALSE;
        out->xy[i] = (UINT)(1024 + (INT)x) | ((UINT)(1024 + (INT)y) << 16);
    }
    out->program = G7_TRI_SM2;
    /* Expected readback only. Neither GPU stage takes this as input. */
    out->color = umd_pack_color(v->r + bias[0], v->g + bias[1], v->b + bias[2], 1);
    out->count = 1;
    return TRUE;
}

static BOOLEAN umd_encode_triangle(G7_DEVICE *dev, const G7_RASTER_CTX *rc,
                                   const G7_SW_VERT v[3], G7_TRI_COMMAND *out) {
    const G7_PIPELINE_STATE *st = &dev->state;
    if (!dev->cb.pfnEscapeCb || !dev->adapter || rc->textured ||
        st->rs[D3DDDIRS_ZENABLE] != D3DZB_FALSE || st->rs[D3DDDIRS_STENCILENABLE] ||
        st->rs[D3DDDIRS_ALPHABLENDENABLE] || st->rs[D3DDDIRS_ALPHATESTENABLE] ||
        (st->rs[D3DDDIRS_COLORWRITEENABLE] & 15u) != 15u ||
        rc->rt_width > G7_TRI_EDGE || rc->rt_height > G7_TRI_EDGE ||
        st->rs[D3DDDIRS_FILLMODE] != D3DFILL_SOLID || st->rs[D3DDDIRS_FOGENABLE])
        return FALSE;
    double area = ((double)v[1].x - v[0].x) * ((double)v[2].y - v[0].y) -
                  ((double)v[1].y - v[0].y) * ((double)v[2].x - v[0].x);
    /* Only deferred SM2 vertices arrive in Y-up coordinates. The
     * positive uniform scale cannot change winding or clip the input. */
    if (st->vs)
        area = ((double)v[1].clip_y - v[0].clip_y) * ((double)v[2].clip_x - v[0].clip_x) -
               ((double)v[1].clip_x - v[0].clip_x) * ((double)v[2].clip_y - v[0].clip_y);
    UINT cull = st->rs[D3DDDIRS_CULLMODE];
    if (area == 0.0 || (cull == D3DCULL_CW && area > 0.0) ||
        (cull == D3DCULL_CCW && area < 0.0)) return FALSE;
    G7_TRI_COMMAND t;
    umd_zero(&t, sizeof(t));
    t.magic = G7_TRI_ID;
    if (st->vs) {
        if (!umd_encode_sm2(st, v, &t)) return FALSE;
        *out = t;
        return TRUE;
    }
    for (UINT i = 0; i < 3; i++) {
        if (v[i].r != v->r || v[i].g != v->g || v[i].b != v->b || v[i].a != v->a) return FALSE;
        if (st->ps && (v[i].u != v->u || v[i].v != v->v || v[i].u1 != v->u1 || v[i].v1 != v->v1)) return FALSE;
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
    G7_TEX_DERIV td = { .valid = TRUE, .u1 = v->u1, .v1 = v->v1 };
    umd_write_pixel_ex(&sample, st, 0, 0, umd_pack_color(v->r, v->g, v->b, v->a),
                       v->u, v->v, v->fog, v->z, FALSE, &td);
    if ((t.color >> 24) != 255u) return FALSE;
    t.count = 1;
    *out = t;
    return TRUE;
}

/* The DDI keeps the render target locked until the end of this draw.
 * Queue equal-color runs without waiting. Keep the original geometry
 * until collection so fallback preserves draw order even on a late fault. */
typedef struct {
    G7_TRIANGLE result;
    G7_SW_VERT fallback[3 * G7_TRI_BATCH];
    HRESULT posted;
} G7_RUN;

typedef struct {
    G7_RUN runs[G7_TRI_SLOTS];
    UINT first, pending;
    BOOLEAN disabled;
} G7_RUNS;

static HRESULT umd_tri_escape(G7_DEVICE *dev, void *payload, UINT size) {
    D3DDDICB_ESCAPE e;
    umd_zero(&e, sizeof(e));
    e.hDevice = dev->hRTDevice;
    e.hContext = dev->hContext;
    e.Flags.HardwareAccess = 1;
    e.pPrivateDriverData = payload;
    e.PrivateDriverDataSize = size;
    return dev->cb.pfnEscapeCb(dev->adapter->hRTAdapter, &e);
}

static void umd_collect_run(G7_DEVICE *dev, const G7_RASTER_CTX *rc, G7_RUNS *q) {
    G7_RUN *run = &q->runs[q->first];
    G7_TRIANGLE *t = &run->result;
    const G7_TRI_COMMAND cmd = t->cmd;
    HRESULT hr = run->posted;
    if (hr == S_OK) hr = umd_tri_escape(dev, t, sizeof(*t));
    BOOLEAN ok = hr == S_OK && cmd.sequence && cmd.sequence <= G7_TRI_MAX_FENCES &&
                 t->cmd.magic == G7_TRI_ID && t->cmd.sequence == cmd.sequence;
    UINT count = 0, hash = 2166136261u;
    if (!ok) {
        q->disabled = TRUE;
        for (UINT i = 0; i < cmd.count; ++i) {
            G7_SW_VERT *v = &run->fallback[i * 3u];
            if (cmd.program == G7_TRI_SM2) {
                /* Submission already validated W=1, Z=0, full 128x128
                 * viewport and every vertex strictly inside the frustum. */
                for (UINT k = 0; k < 3; ++k) {
                    umd_sm2_fallback(&v[k]);
                    v[k].x = 63.5f + 64.0f * v[k].clip_x;
                    v[k].y = 63.5f - 64.0f * v[k].clip_y;
                }
            }
            umd_raster_triangle(rc, &dev->state, v[0], v[1], v[2]);
        }
    } else {
        for (UINT j = 0; j < G7_TRI_WORDS; j++) {
            hash = (hash ^ t->mask[j]) * 16777619u;
            UINT bits = t->mask[j];
            if (!bits) continue;
            for (UINT b = 0; b < 32; b++) {
                if (!(bits & (1u << b))) continue;
                UINT xy = j * 32u + b;
                LONG x = xy % G7_TRI_EDGE, y = xy / G7_TRI_EDGE;
                if (x >= rc->clip.left && x < rc->clip.right &&
                    y >= rc->clip.top && y < rc->clip.bottom) {
                    UINT32 *row = (UINT32 *)(rc->rt_ptr + (SIZE_T)y * rc->rt_pitch);
                    row[x] = cmd.color;
                }
                count++;
            }
        }
    }
    if (!InterlockedCompareExchange(&g7_tri_lock, 1, 0)) {
        g7_tri_receipt[0] = (UINT)hr;
        g7_tri_receipt[1] = ok ? cmd.sequence : 0;
        g7_tri_receipt[2] = cmd.color;
        g7_tri_receipt[3] = count;
        g7_tri_receipt[4] = ok ? hash : 0;
        InterlockedExchange(&g7_tri_lock, 0);
    }
    t->cmd.count = 0;
    q->first = (q->first + 1u) % G7_TRI_SLOTS;
    --q->pending;
}

static G7_RUN *umd_next_run(G7_RUNS *q) {
    return &q->runs[(q->first + q->pending) % G7_TRI_SLOTS];
}

static void umd_post_run(G7_DEVICE *dev, const G7_RASTER_CTX *rc, G7_RUNS *q) {
    G7_RUN *run = umd_next_run(q);
    G7_TRI_COMMAND *cmd = &run->result.cmd;
    if (!cmd->count) return;
    run->posted = umd_tri_escape(dev, cmd, sizeof(*cmd));
    if (run->posted != S_OK) q->disabled = TRUE;
    if (++q->pending == G7_TRI_SLOTS) umd_collect_run(dev, rc, q);
}

static void umd_finish_runs(G7_DEVICE *dev, const G7_RASTER_CTX *rc, G7_RUNS *q) {
    if (!q) return;
    umd_post_run(dev, rc, q);
    while (q->pending) umd_collect_run(dev, rc, q);
}

static BOOLEAN umd_queue_triangle(G7_DEVICE *dev, const G7_RASTER_CTX *rc,
                                  G7_RUNS **queue, const G7_SW_VERT v[3]) {
    G7_TRI_COMMAND cmd;
    G7_RUNS *q = *queue;
    if ((q && q->disabled) || !umd_encode_triangle(dev, rc, v, &cmd)) return FALSE;
    if (!q) {
        q = *queue = umd_alloc(sizeof(*q));
        if (!q) return FALSE;
    }
    G7_RUN *run = umd_next_run(q);
    const G7_TRI_COMMAND *prior = &run->result.cmd;
    if (prior->count && (prior->color != cmd.color || prior->program != cmd.program ||
                         prior->diffuse != cmd.diffuse || prior->add != cmd.add)) {
        umd_post_run(dev, rc, q);
        if (q->disabled) return FALSE;
        run = umd_next_run(q);
    }
    G7_TRI_COMMAND *dst = &run->result.cmd;
    UINT offset = dst->count * 3u;
    if (!offset) *dst = cmd;
    else {
        umd_copy(&dst->xy[offset], cmd.xy, 3u * sizeof(UINT));
        ++dst->count;
    }
    umd_copy(&run->fallback[offset], v, 3u * sizeof(*v));
    if (dst->count == G7_TRI_BATCH) umd_post_run(dev, rc, q);
    return TRUE;
}
