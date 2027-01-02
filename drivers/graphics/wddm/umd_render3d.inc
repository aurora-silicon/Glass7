/* SPDX-License-Identifier: MIT
 * Glass7 WDDM 1.1 User-Mode Display Driver (UMD) General 3D GPU Offload
 * (Render3D v2, BAR2 +0x640..+0x67C, 'G73D').
 *
 * Included in three clean phases under G7_LAB_PS20:
 *   1. G7_UMD_RENDER3D_TYPES — shared ABI/escape/reloc/state types (in umd_kmd.h)
 *   2. G7_UMD_RENDER3D_CORE  — SHA-256, adapter probe, staging, flush, sync, clear (in umd.c)
 *   3. G7_UMD_RENDER3D_DRAW  — general 3D draw encoder (in umd_raster.inc)
 *
 * Freestanding Win7 x64 PE32+ DLL (zero CRT/libm imports).
 */

#ifdef G7_UMD_RENDER3D_TYPES
#undef G7_UMD_RENDER3D_TYPES

#if defined(__has_include)
#if __has_include("render3d_abi.h")
#include "render3d_abi.h"
#endif
#endif

#ifndef G7_RENDER3D_ABI_H
#error "render3d_abi.h is required to build umd_render3d.inc"
#endif

#define G7_KMD_STDALLOC_3D_APERTURE 5u

#define G7_ADAPTER_PRIV_MAGIC       0x47375033u /* 'G7P3' */
#define G7_ADAPTER_PRIV_VERSION     1u

typedef struct {
    UINT32 magic;
    UINT32 abi_version;
    UINT32 render3d_version;
    UINT32 render3d_caps;
    UINT32 accel2d_caps;
    UINT32 ring_bytes;
    UINT32 stage_bytes;
    UINT32 reserved;
} G7_ADAPTER_PRIVATE_DATA;
_Static_assert(sizeof(G7_ADAPTER_PRIVATE_DATA) == 32u, "G7_ADAPTER_PRIVATE_DATA must be 32 bytes");

#define G7_3D_SYNC_MAGIC         0x47373353u /* 'G73S' */
#define G7_3D_ESC_QUERY_CAPS     1u
#define G7_3D_ESC_SYNC_READ      2u
#define G7_3D_ESC_MARK_CPU_DIRTY 3u
#define G7_3D_ESC_DISCARD_RES    4u
#define G7_3D_ESC_STATS          5u

typedef struct {
    UINT32 magic;
    UINT32 op;
    UINT32 hAllocation;
    UINT32 res_id;
    UINT32 res_kind;
    UINT32 caps_out;
    UINT32 status_out;
    UINT32 arg_out;
} G7_3D_SYNC_ESCAPE;
_Static_assert(sizeof(G7_3D_SYNC_ESCAPE) == 32u, "G7_3D_SYNC_ESCAPE must be 32 bytes");

#define G7_RENDER_3D_MAX_ALLOCS    64u
#define G7_RENDER_3D_MAX_RELOCS    256u
#define G7_RENDER_3D_MAX_OP_BYTES  20480u
#define G7_RENDER_3D_NO_ALLOC      0xFFFFFFFFu

#define G7_R3D_RELOC_FLAG_WRITE     (1u << 0)
#define G7_R3D_RELOC_FLAG_READ      (1u << 1)
#define G7_R3D_RELOC_FLAG_WRITEBACK (1u << 2)

typedef struct {
    UINT32 magic;
    UINT32 version;
    UINT32 batch_flags;
    UINT32 op_count;
    UINT32 op_bytes;
    UINT32 reloc_count;
    UINT32 reserved[2];
} G7_RENDER_3D_UMD_HDR;
_Static_assert(sizeof(G7_RENDER_3D_UMD_HDR) == 32u, "G7_RENDER_3D_UMD_HDR must be 32 bytes");

typedef struct {
    UINT32 op_gpa_offset;
    UINT32 alloc_idx;
    UINT32 alloc_offset;
    UINT32 byte_size;
    UINT32 flags;
    UINT32 reserved;
} G7_RENDER_3D_RELOC;
_Static_assert(sizeof(G7_RENDER_3D_RELOC) == 24u, "G7_RENDER_3D_RELOC must be 24 bytes");

#define G7_R3D_DEFAULT_STAGE_BYTES (32u * 1024u * 1024u)
#define G7_R3D_INIT_STAGE_BYTES    (2u * 1024u * 1024u)
#define G7_R3D_TRANSIENT_VB_ID     0xFFFFFFF0u
#define G7_R3D_TRANSIENT_IB_ID     0xFFFFFFF1u
#define G7_MAX_PS_CONSTS           224u

typedef struct {
    UINT32             caps;
    UINT32             version;
    UINT32             stage_cap;
    UINT32             stage_max;
    UINT32             next_res_id;
    UINT32             batch_flags;
    UINT32             op_count;
    UINT32             op_bytes;
    UINT32             reloc_count;
    UINT32             draw_count;
    UINT32             alloc_count;
    D3DKMT_HANDLE      last_dst;
    D3DKMT_HANDLE      bound_rt_alloc;
    UINT32             bound_ds_id;
    UINT8              bound_rt_srgb;
    UINT8              bound_rt_pad[3];
    D3DKMT_HANDLE      upload_alloc[2];
    UINT32             upload_idx;
    UINT32             upload_size;
    UINT8             *staging_cpu;
    UINT32             staging_used;
    UCHAR             *ops_buf;
    G7_RENDER_3D_RELOC *relocs;
    D3DKMT_HANDLE      batch_allocs[G7_RENDER_3D_MAX_ALLOCS];
    UINT8              batch_alloc_write[G7_RENDER_3D_MAX_ALLOCS];
} G7_R3D_DEVICE;

/* Forward declarations for cross-file UMD hooks. */
static void    umd_r3d_query_adapter(G7_ADAPTER *ad);
#ifdef G7_ENABLE_SM3_CAPS
static void    umd_r3d_apply_sm3_caps(D3DCAPS9 *c, UINT32 r3d_caps);
#endif
static void    umd_r3d_init_device(G7_DEVICE *dev);
static void    umd_r3d_destroy_device(G7_DEVICE *dev);
static HRESULT umd_r3d_escape(G7_DEVICE *dev, UINT32 op, D3DKMT_HANDLE hAlloc,
                              UINT32 res_id, UINT32 res_kind);
static HRESULT umd_r3d_flush_batch(G7_DEVICE *dev);
static void    umd_r3d_wait_alloc(G7_DEVICE *dev, D3DKMT_HANDLE h_sync);
static void    umd_r3d_wait_idle(G7_DEVICE *dev);
static void    umd_r3d_sync_read(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc);
static void    umd_r3d_mark_cpu_dirty(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc);
static void    umd_r3d_discard_res(G7_DEVICE *dev, UINT32 res_kind, UINT32 res_id);
static void    umd_r3d_sha256(const UINT8 *data, SIZE_T len, UINT8 out[32]);
static BOOLEAN umd_r3d_validate_sm3_bytecode(const UINT *code, UINT words, BOOLEAN is_vs);
static BOOLEAN umd_r3d_try_clear(G7_DEVICE *dev, CONST D3DDDIARG_CLEAR *pData,
                                 UINT NumRect, CONST RECT *pRect, HRESULT *out_hr);

#endif /* G7_UMD_RENDER3D_TYPES */

/* ============================================================================
 * Phase 2: SHA-256, adapter capability query, staging, flush, sync, and clear
 * ============================================================================ */
#ifdef G7_UMD_RENDER3D_CORE
#undef G7_UMD_RENDER3D_CORE

static UINT32 umd_r3d_f32_bits(FLOAT v) {
    union {
        FLOAT  f;
        UINT32 u;
    } x;
    x.f = v;
    return x.u;
}

static UINT32 umd_r3d_rotr32(UINT32 x, UINT32 n) {
    return (x >> n) | (x << (32u - n));
}

/* Freestanding FIPS 180-4 SHA-256 (zero CRT, < 512 B stack). */
static void umd_r3d_sha256_block(UINT32 state[8], const UINT8 block[64]) {
    static const UINT32 k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    UINT32 w[64];
    for (UINT i = 0u; i < 16u; ++i) {
        w[i] = ((UINT32)block[i * 4u + 0u] << 24u) |
               ((UINT32)block[i * 4u + 1u] << 16u) |
               ((UINT32)block[i * 4u + 2u] <<  8u) |
               ((UINT32)block[i * 4u + 3u]);
    }
    for (UINT i = 16u; i < 64u; ++i) {
        UINT32 s0 = umd_r3d_rotr32(w[i - 15u], 7u) ^
                    umd_r3d_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        UINT32 s1 = umd_r3d_rotr32(w[i - 2u], 17u) ^
                    umd_r3d_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    UINT32 a = state[0], b = state[1], c = state[2], d = state[3];
    UINT32 e = state[4], f = state[5], g = state[6], h = state[7];

    for (UINT i = 0u; i < 64u; ++i) {
        UINT32 S1 = umd_r3d_rotr32(e, 6u) ^ umd_r3d_rotr32(e, 11u) ^ umd_r3d_rotr32(e, 25u);
        UINT32 ch = (e & f) ^ ((~e) & g);
        UINT32 t1 = h + S1 + ch + k[i] + w[i];
        UINT32 S0 = umd_r3d_rotr32(a, 2u) ^ umd_r3d_rotr32(a, 13u) ^ umd_r3d_rotr32(a, 22u);
        UINT32 maj = (a & b) ^ (a & c) ^ (b & c);
        UINT32 t2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void umd_r3d_sha256(const UINT8 *data, SIZE_T len, UINT8 out[32]) {
    UINT32 state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    SIZE_T off = 0u;
    while (len - off >= 64u) {
        umd_r3d_sha256_block(state, data + off);
        off += 64u;
    }

    UINT8 tail[128];
    umd_zero(tail, sizeof(tail));
    SIZE_T rem = len - off;
    if (rem > 0u)
        umd_copy(tail, data + off, rem);
    tail[rem] = 0x80u;
    SIZE_T total_blocks = (rem + 9u <= 64u) ? 1u : 2u;
    UINT64 bit_len = (UINT64)len * 8ull;
    SIZE_T len_off = total_blocks * 64u - 8u;
    for (UINT i = 0u; i < 8u; ++i)
        tail[len_off + i] = (UINT8)(bit_len >> (56u - i * 8u));

    umd_r3d_sha256_block(state, tail);
    if (total_blocks == 2u)
        umd_r3d_sha256_block(state, tail + 64u);

    for (UINT i = 0u; i < 8u; ++i) {
        out[i * 4u + 0u] = (UINT8)(state[i] >> 24u);
        out[i * 4u + 1u] = (UINT8)(state[i] >> 16u);
        out[i * 4u + 2u] = (UINT8)(state[i] >>  8u);
        out[i * 4u + 3u] = (UINT8)(state[i]);
    }
}

static BOOLEAN umd_r3d_validate_sm3_bytecode(const UINT *code, UINT words, BOOLEAN is_vs) {
    if (!code || words < 2u || words > UMD_SM2_MAX_WORDS)
        return FALSE;
    UINT ver = code[0];
    UINT prefix = is_vs ? 0xFFFE0000u : 0xFFFF0000u;
    if ((ver & 0xFFFF0000u) != prefix)
        return FALSE;
    UINT maj = (ver >> 8u) & 0xFFu;
    UINT min = ver & 0xFFu;
    BOOLEAN ver_ok = (maj == 3u && min == 0u) ? TRUE : FALSE;
#ifdef G7_ENABLE_SM3_CAPS
    if (maj == 2u && min > 0u)
        ver_ok = TRUE;
#endif
    if (!ver_ok)
        return FALSE;
    if (code[words - 1u] != 0x0000FFFFu)
        return FALSE;

    UINT pos = 1u;
    while (pos < words - 1u) {
        UINT tok = code[pos++];
        UINT op = tok & 0xFFFFu;
        if (op == 0xFFFFu)
            return FALSE; /* Premature END before final token */
        if (op == 0xFFFEu) { /* D3DSIO_COMMENT */
            UINT clen = (tok >> 16u) & 0x7FFFu;
            if (clen > (words - 1u) - pos)
                return FALSE;
            pos += clen;
            continue;
        }
        UINT ilen = (tok >> 24u) & 0x0Fu;
        if (ilen > (words - 1u) - pos)
            return FALSE;
        pos += ilen;
    }
    return (pos == words - 1u && code[pos] == 0x0000FFFFu) ? TRUE : FALSE;
}

static void umd_r3d_query_adapter(G7_ADAPTER *ad) {
    if (!ad)
        return;
    ad->render3d_caps = 0u;
    ad->render3d_version = 0u;
    ad->render3d_stage_bytes = 0u;
    if (!ad->cb.pfnQueryAdapterInfoCb)
        return;

    G7_ADAPTER_PRIVATE_DATA priv;
    umd_zero(&priv, sizeof(priv));
    D3DDDICB_QUERYADAPTERINFO qai;
    umd_zero(&qai, sizeof(qai));
    qai.pPrivateDriverData = &priv;
    qai.PrivateDriverDataSize = sizeof(priv);

    if (SUCCEEDED(ad->cb.pfnQueryAdapterInfoCb(ad->hRTAdapter, &qai)) &&
        priv.magic == G7_ADAPTER_PRIV_MAGIC &&
        priv.abi_version == G7_ADAPTER_PRIV_VERSION &&
        priv.render3d_version == G7_3D_VERSION &&
        (priv.render3d_caps & G7_3D_CAP_RENDER3D) != 0u) {
        ad->render3d_version = priv.render3d_version;
        ad->render3d_caps = priv.render3d_caps;
        ad->render3d_stage_bytes = priv.stage_bytes;
    }
}

#ifdef G7_ENABLE_SM3_CAPS
static void umd_r3d_apply_sm3_caps(D3DCAPS9 *c, UINT32 r3d_caps) {
    if (!c || (r3d_caps & G7_3D_CAP_SM3_DYNAMIC) == 0u)
        return;
    c->VertexShaderVersion = D3DVS_VERSION(3u, 0u);
    c->PixelShaderVersion = D3DPS_VERSION(3u, 0u);
    c->MaxTextureWidth = 4096u;
    c->MaxTextureHeight = 4096u;
    c->MaxPrimitiveCount = 0xFFFFFu;
    c->MaxVertexIndex = 0xFFFFFu;
    c->MaxVertexShaderConst = G7_MAX_VS_CONSTS;
    c->MaxVertexShader30InstructionSlots = 512u;
    c->MaxPixelShader30InstructionSlots = 512u;
    c->MaxVShaderInstructionsExecuted = 65535u;
    c->MaxPShaderInstructionsExecuted = 65535u;
    c->VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
    c->VS20Caps.DynamicFlowControlDepth = 24;
    c->VS20Caps.NumTemps = 32;
    c->VS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE |
                       D3DPS20CAPS_GRADIENTINSTRUCTIONS |
                       D3DPS20CAPS_PREDICATION |
                       D3DPS20CAPS_NODEPENDENTREADLIMIT |
                       D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
    c->PS20Caps.DynamicFlowControlDepth = 24;
    c->PS20Caps.NumTemps = 32;
    c->PS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.NumInstructionSlots = 512;
}
#endif

static HRESULT umd_r3d_escape(G7_DEVICE *dev, UINT32 op, D3DKMT_HANDLE hAlloc,
                              UINT32 res_id, UINT32 res_kind) {
    if (!dev || !dev->cb.pfnEscapeCb || !dev->adapter)
        return E_NOTIMPL;

    G7_3D_SYNC_ESCAPE esc;
    umd_zero(&esc, sizeof(esc));
    esc.magic = G7_3D_SYNC_MAGIC;
    esc.op = op;
    esc.hAllocation = hAlloc;
    esc.res_id = res_id;
    esc.res_kind = res_kind;

    D3DDDICB_ESCAPE e;
    umd_zero(&e, sizeof(e));
    e.hDevice = dev->hRTDevice;
    e.hContext = dev->hContext;
    e.Flags.HardwareAccess = 1u;
    e.pPrivateDriverData = &esc;
    e.PrivateDriverDataSize = sizeof(esc);

    HRESULT hr = dev->cb.pfnEscapeCb(dev->adapter->hRTAdapter, &e);
    if (SUCCEEDED(hr)) {
        dev->r3d.caps = esc.caps_out;
    }
    return hr;
}

static void umd_r3d_init_device(G7_DEVICE *dev) {
    if (!dev)
        return;
    umd_zero(&dev->r3d, sizeof(dev->r3d));
    dev->r3d.next_res_id = 0x10000u; /* Disjoint from KMD low surf_id range */
    dev->r3d.bound_rt_srgb = 0xFFu;

    if (!dev->adapter || (dev->adapter->render3d_caps & G7_3D_CAP_RENDER3D) == 0u)
        return;

    /* Confirm live BAR2 G73D status via escape (handles fault latch since OpenAdapter). */
    if (FAILED(umd_r3d_escape(dev, G7_3D_ESC_QUERY_CAPS, 0u, 0u, 0u)) ||
        (dev->r3d.caps & G7_3D_CAP_RENDER3D) == 0u) {
        dev->r3d.caps = 0u;
        return;
    }

    dev->r3d.version = dev->adapter->render3d_version;
    UINT32 max_bytes = G7_R3D_DEFAULT_STAGE_BYTES;
    if (dev->adapter->render3d_stage_bytes > 0u &&
        dev->adapter->render3d_stage_bytes < max_bytes) {
        max_bytes = dev->adapter->render3d_stage_bytes & ~4095u;
    }
    if (max_bytes < 65536u) {
        dev->r3d.caps = 0u;
        return;
    }
    UINT32 init_bytes = (max_bytes < G7_R3D_INIT_STAGE_BYTES) ? max_bytes
                                                              : G7_R3D_INIT_STAGE_BYTES;

    dev->r3d.staging_cpu = (UINT8 *)umd_alloc(init_bytes);
    dev->r3d.ops_buf = (UCHAR *)umd_alloc(G7_RENDER_3D_MAX_OP_BYTES);
    dev->r3d.relocs = (G7_RENDER_3D_RELOC *)umd_alloc(
        G7_RENDER_3D_MAX_RELOCS * sizeof(G7_RENDER_3D_RELOC));
    if (!dev->r3d.staging_cpu || !dev->r3d.ops_buf || !dev->r3d.relocs) {
        umd_r3d_destroy_device(dev);
        return;
    }
    dev->r3d.stage_cap = init_bytes;
    dev->r3d.stage_max = max_bytes;
}

static void umd_r3d_destroy_device(G7_DEVICE *dev) {
    if (!dev)
        return;
    if (dev->r3d.op_count > 0u)
        (void)umd_r3d_flush_batch(dev);

    for (UINT i = 0u; i < 2u; ++i) {
        if (dev->r3d.upload_alloc[i] && dev->cb.pfnDeallocateCb) {
            D3DDDICB_DEALLOCATE de;
            umd_zero(&de, sizeof(de));
            de.NumAllocations = 1u;
            de.HandleList = &dev->r3d.upload_alloc[i];
            (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &de);
            dev->r3d.upload_alloc[i] = 0u;
        }
    }
    if (dev->r3d.staging_cpu) {
        umd_free(dev->r3d.staging_cpu);
        dev->r3d.staging_cpu = NULL;
    }
    if (dev->r3d.ops_buf) {
        umd_free(dev->r3d.ops_buf);
        dev->r3d.ops_buf = NULL;
    }
    if (dev->r3d.relocs) {
        umd_free(dev->r3d.relocs);
        dev->r3d.relocs = NULL;
    }
    dev->r3d.caps = 0u;
    dev->r3d.stage_cap = 0u;
    dev->r3d.stage_max = 0u;
}

static BOOLEAN umd_r3d_ensure_staging_cap(G7_DEVICE *dev, UINT32 need_bytes) {
    if (!dev || need_bytes == 0u)
        return TRUE;
    if (need_bytes <= dev->r3d.stage_cap)
        return TRUE;
    if (need_bytes > dev->r3d.stage_max)
        return FALSE;

    if (dev->r3d.op_count > 0u) {
        if (FAILED(umd_r3d_flush_batch(dev)))
            return FALSE;
    }
    /* Wait for prior upload allocations to retire before deallocating them. */
    umd_r3d_wait_idle(dev);

    UINT32 new_cap = dev->r3d.stage_cap ? dev->r3d.stage_cap : G7_R3D_INIT_STAGE_BYTES;
    while (new_cap < need_bytes && new_cap < dev->r3d.stage_max) {
        if (new_cap > dev->r3d.stage_max / 2u) {
            new_cap = dev->r3d.stage_max;
            break;
        }
        new_cap <<= 1;
    }
    new_cap = (new_cap + 4095u) & ~4095u;
    if (new_cap > dev->r3d.stage_max)
        new_cap = dev->r3d.stage_max;
    if (new_cap < need_bytes)
        return FALSE;

    UINT8 *new_buf = (UINT8 *)umd_alloc(new_cap);
    if (!new_buf)
        return FALSE;

    for (UINT i = 0u; i < 2u; ++i) {
        if (dev->r3d.upload_alloc[i] && dev->cb.pfnDeallocateCb) {
            D3DDDICB_DEALLOCATE de;
            umd_zero(&de, sizeof(de));
            de.NumAllocations = 1u;
            de.HandleList = &dev->r3d.upload_alloc[i];
            (void)dev->cb.pfnDeallocateCb(dev->hRTDevice, &de);
            dev->r3d.upload_alloc[i] = 0u;
        }
    }
    if (dev->r3d.staging_cpu)
        umd_free(dev->r3d.staging_cpu);
    dev->r3d.staging_cpu = new_buf;
    dev->r3d.stage_cap = new_cap;
    dev->r3d.staging_used = 0u;
    dev->r3d.upload_size = 0u;
    return TRUE;
}

static BOOLEAN umd_r3d_ensure_upload_allocs(G7_DEVICE *dev) {
    if (!dev || !dev->r3d.stage_cap || !dev->cb.pfnAllocateCb)
        return FALSE;
    if (dev->r3d.upload_alloc[0] && dev->r3d.upload_alloc[1])
        return TRUE;

    UINT32 sz = dev->r3d.stage_cap;
    G7_KMD_SURFACE desc;
    umd_zero(&desc, sizeof(desc));
    desc.type = G7_KMD_STDALLOC_3D_APERTURE;
    desc.width = sz;
    desc.height = 1u;
    desc.pitch = sz;
    desc.usage = sz;
    desc.format = D3DDDIFMT_VERTEXDATA;

    for (UINT i = 0u; i < 2u; ++i) {
        if (dev->r3d.upload_alloc[i])
            continue;
        D3DDDI_ALLOCATIONINFO ai;
        umd_zero(&ai, sizeof(ai));
        ai.pPrivateDriverData = &desc;
        ai.PrivateDriverDataSize = sizeof(desc);
        ai.VidPnSourceId = D3DDDI_ID_NOTAPPLICABLE;

        D3DDDICB_ALLOCATE acb;
        umd_zero(&acb, sizeof(acb));
        acb.NumAllocations = 1u;
        acb.pAllocationInfo = &ai;
        if (FAILED(dev->cb.pfnAllocateCb(dev->hRTDevice, &acb)) || !ai.hAllocation)
            return FALSE;
        dev->r3d.upload_alloc[i] = ai.hAllocation;
    }
    dev->r3d.upload_size = sz;
    return TRUE;
}

static UINT32 umd_r3d_add_batch_alloc(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc, BOOLEAN is_write) {
    if (!dev || !hAlloc)
        return G7_RENDER_3D_NO_ALLOC;
    for (UINT32 i = 0u; i < dev->r3d.alloc_count; ++i) {
        if (dev->r3d.batch_allocs[i] == hAlloc) {
            if (is_write)
                dev->r3d.batch_alloc_write[i] = 1u;
            return i;
        }
    }
    if (dev->r3d.alloc_count >= G7_RENDER_3D_MAX_ALLOCS)
        return G7_RENDER_3D_NO_ALLOC;
    UINT32 idx = dev->r3d.alloc_count++;
    dev->r3d.batch_allocs[idx] = hAlloc;
    dev->r3d.batch_alloc_write[idx] = is_write ? 1u : 0u;
    return idx;
}

static BOOLEAN umd_r3d_add_reloc(G7_DEVICE *dev, UINT32 op_gpa_off, D3DKMT_HANDLE hAlloc,
                                 UINT32 alloc_off, UINT32 byte_size, UINT32 flags) {
    if (!dev || !hAlloc || byte_size == 0u ||
        dev->r3d.reloc_count >= G7_RENDER_3D_MAX_RELOCS)
        return FALSE;
    BOOLEAN is_w = ((flags & G7_R3D_RELOC_FLAG_WRITE) != 0u) ? TRUE : FALSE;
    UINT32 aidx = umd_r3d_add_batch_alloc(dev, hAlloc, is_w);
    if (aidx == G7_RENDER_3D_NO_ALLOC)
        return FALSE;
    G7_RENDER_3D_RELOC *rl = &dev->r3d.relocs[dev->r3d.reloc_count++];
    rl->op_gpa_offset = op_gpa_off;
    rl->alloc_idx = aidx;
    rl->alloc_offset = alloc_off;
    rl->byte_size = byte_size;
    rl->flags = flags;
    rl->reserved = 0u;
    return TRUE;
}

static BOOLEAN umd_r3d_stage_append(G7_DEVICE *dev, const VOID *src, UINT32 bytes,
                                    UINT32 *out_off) {
    if (!dev || !src || bytes == 0u || !dev->r3d.staging_cpu)
        return FALSE;
    UINT32 aligned = (bytes + 15u) & ~15u;
    if (aligned > dev->r3d.stage_cap || dev->r3d.staging_used > dev->r3d.stage_cap - aligned)
        return FALSE;
    UINT32 off = dev->r3d.staging_used;
    umd_copy(dev->r3d.staging_cpu + off, src, bytes);
    if (aligned > bytes)
        umd_zero(dev->r3d.staging_cpu + off + bytes, aligned - bytes);
    dev->r3d.staging_used = off + aligned;
    *out_off = off;
    return TRUE;
}

static BOOLEAN umd_r3d_emit_raw_op(G7_DEVICE *dev, const VOID *op_data, UINT32 op_size,
                                   UINT32 *out_op_off) {
    if (!dev || !op_data || (op_size & 7u) != 0u || !dev->r3d.ops_buf)
        return FALSE;
    if (dev->r3d.op_count >= G7_3D_MAX_OPS_PER_BATCH ||
        dev->r3d.op_bytes > G7_RENDER_3D_MAX_OP_BYTES - op_size)
        return FALSE;
    UINT32 off = dev->r3d.op_bytes;
    umd_copy(dev->r3d.ops_buf + off, op_data, op_size);
    dev->r3d.op_bytes = off + op_size;
    dev->r3d.op_count++;
    if (out_op_off)
        *out_op_off = off;
    return TRUE;
}

static HRESULT umd_r3d_flush_batch(G7_DEVICE *dev) {
    if (!dev)
        return E_INVALIDARG;
    UINT32 op_count = dev->r3d.op_count;
    if (op_count == 0u)
        return S_OK;

    UINT32 op_bytes = dev->r3d.op_bytes;
    UINT32 reloc_count = dev->r3d.reloc_count;
    UINT32 alloc_count = dev->r3d.alloc_count;
    UINT32 staging_used = dev->r3d.staging_used;
    UINT32 batch_flags = dev->r3d.batch_flags;
    UINT32 cur_upload = dev->r3d.upload_idx;

    dev->r3d.op_count = 0u;
    dev->r3d.op_bytes = 0u;
    dev->r3d.reloc_count = 0u;
    dev->r3d.draw_count = 0u;
    dev->r3d.alloc_count = 0u;
    dev->r3d.staging_used = 0u;
    dev->r3d.batch_flags = 0u;
    dev->r3d.bound_rt_alloc = 0u;
    dev->r3d.bound_ds_id = 0u;
    dev->r3d.bound_rt_srgb = 0xFFu;

    /* Preserve strict draw order with Accel2D and pending 1:1 KM blts. */
    if (dev->accel2d_batch.op_count > 0u) {
        HRESULT hr2 = umd_flush_accel2d_batch(dev);
        if (FAILED(hr2))
            return hr2;
    }
    if (dev->pending_blts.rect_count > 0u) {
        HRESULT hr1 = umd_flush_pending_blts(dev);
        if (FAILED(hr1))
            return hr1;
    }

    if (staging_used > 0u) {
        D3DKMT_HANDLE h_up = dev->r3d.upload_alloc[cur_upload];
        if (!h_up || !dev->cb.pfnLockCb || !dev->cb.pfnUnlockCb) {
            dev->r3d.caps = 0u;
            return D3DDDIERR_INVALIDCALL;
        }
        D3DDDICB_LOCK lcb;
        umd_zero(&lcb, sizeof(lcb));
        lcb.hAllocation = h_up;
        lcb.Flags.LockEntire = 1u;
        lcb.Flags.WriteOnly = 1u;
        HRESULT lhr = dev->cb.pfnLockCb(dev->hRTDevice, &lcb);
        if (FAILED(lhr) || !lcb.pData) {
            if (SUCCEEDED(lhr)) {
                D3DDDICB_UNLOCK ucb;
                ucb.NumAllocations = 1u;
                ucb.phAllocations = &h_up;
                (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &ucb);
            }
            dev->r3d.caps = 0u;
            return FAILED(lhr) ? lhr : E_OUTOFMEMORY;
        }
        umd_copy(lcb.pData, dev->r3d.staging_cpu, staging_used);
        D3DDDICB_UNLOCK ucb;
        ucb.NumAllocations = 1u;
        ucb.phAllocations = &h_up;
        (void)dev->cb.pfnUnlockCb(dev->hRTDevice, &ucb);
        dev->r3d.upload_idx = cur_upload ^ 1u;
    }

    SIZE_T reloc_bytes = (SIZE_T)reloc_count * sizeof(G7_RENDER_3D_RELOC);
    SIZE_T total_cmd = sizeof(G7_RENDER_3D_UMD_HDR) + (SIZE_T)op_bytes + reloc_bytes;
    if (!dev->hContext || !dev->cb.pfnRenderCb ||
        !dev->cmd_buf || !dev->alloc_list ||
        total_cmd > (SIZE_T)dev->cmd_buf_size ||
        alloc_count > dev->alloc_list_size) {
        dev->r3d.caps = 0u;
        return D3DDDIERR_INVALIDCALL;
    }

    G7_RENDER_3D_UMD_HDR hdr;
    umd_zero(&hdr, sizeof(hdr));
    hdr.magic = G7_RENDER_3D_MAGIC;
    hdr.version = G7_RENDER_3D_VERSION;
    hdr.batch_flags = batch_flags;
    hdr.op_count = op_count;
    hdr.op_bytes = op_bytes;
    hdr.reloc_count = reloc_count;

    UINT8 *dst = (UINT8 *)dev->cmd_buf;
    umd_copy(dst, &hdr, sizeof(hdr));
    umd_copy(dst + sizeof(hdr), dev->r3d.ops_buf, op_bytes);
    if (reloc_bytes > 0u)
        umd_copy(dst + sizeof(hdr) + op_bytes, dev->r3d.relocs, reloc_bytes);

    for (UINT32 i = 0u; i < alloc_count; ++i) {
        umd_zero(&dev->alloc_list[i], sizeof(D3DDDI_ALLOCATIONLIST));
        dev->alloc_list[i].hAllocation = dev->r3d.batch_allocs[i];
        dev->alloc_list[i].WriteOperation = dev->r3d.batch_alloc_write[i];
    }

    D3DDDICB_RENDER rcb;
    umd_zero(&rcb, sizeof(rcb));
    rcb.CommandLength = (UINT)total_cmd;
    rcb.CommandOffset = 0u;
    rcb.NumAllocations = alloc_count;
    rcb.NumPatchLocations = 0u;
    rcb.hContext = dev->hContext;

    HRESULT hr = dev->cb.pfnRenderCb(dev->hRTDevice, &rcb);
    if (FAILED(hr)) {
        dev->r3d.caps = 0u;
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

static void umd_r3d_wait_alloc(G7_DEVICE *dev, D3DKMT_HANDLE h_sync) {
    if (!dev || !dev->r3d.caps || !h_sync || !dev->cb.pfnLockCb || !dev->cb.pfnUnlockCb)
        return;
    for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
        for (UINT k = 0u; k < r->surf_count; ++k) {
            if (r->subs[k].has_km_alloc && r->subs[k].hAllocation == h_sync) {
                if (r->subs[k].app_locked)
                    return;
                goto do_wait;
            }
        }
    }
    return;
do_wait:
    {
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
}

static void umd_r3d_wait_idle(G7_DEVICE *dev) {
    if (!dev || !dev->r3d.caps || !dev->r3d.last_dst)
        return;
    D3DKMT_HANDLE h = dev->r3d.last_dst;
    dev->r3d.last_dst = 0u;
    umd_r3d_wait_alloc(dev, h);
}

static void umd_r3d_sync_read(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc) {
    if (!dev || !dev->r3d.caps || !hAlloc)
        return;
    if (dev->r3d.op_count > 0u)
        (void)umd_r3d_flush_batch(dev);
    /* Retire VidSch DMA fence BEFORE HardwareAccess escape (avoid dxgmms1 0x10E). */
    umd_r3d_wait_alloc(dev, hAlloc);
    (void)umd_r3d_escape(dev, G7_3D_ESC_SYNC_READ, hAlloc, 0u, 0u);
    for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
        for (UINT k = 0u; k < r->surf_count; ++k) {
            if (r->subs[k].has_km_alloc && r->subs[k].hAllocation == hAlloc)
                r->subs[k].r3d_gpu_dirty = FALSE;
        }
    }
}

static void umd_r3d_mark_cpu_dirty(G7_DEVICE *dev, D3DKMT_HANDLE hAlloc) {
    if (!dev || !dev->r3d.caps || !hAlloc)
        return;
    (void)umd_r3d_escape(dev, G7_3D_ESC_MARK_CPU_DIRTY, hAlloc, 0u, 0u);
    for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
        for (UINT k = 0u; k < r->surf_count; ++k) {
            if (r->subs[k].has_km_alloc && r->subs[k].hAllocation == hAlloc) {
                r->subs[k].r3d_gpu_dirty = FALSE;
                r->subs[k].r3d_cpu_dirty = TRUE;
                r->r3d_cpu_ver++;
            }
        }
    }
}

static void umd_r3d_discard_res(G7_DEVICE *dev, UINT32 res_kind, UINT32 res_id) {
    if (!dev || !dev->r3d.caps || res_id == 0u)
        return;
    if (dev->r3d.op_count > 0u)
        (void)umd_r3d_flush_batch(dev);
    (void)umd_r3d_escape(dev, G7_3D_ESC_DISCARD_RES, 0u, res_id, res_kind);
}

static UINT32 umd_r3d_rt_fmt(D3DDDIFORMAT fmt) {
    if (fmt == D3DDDIFMT_A8R8G8B8) return G7_3D_RT_FMT_BGRA8;
    if (fmt == D3DDDIFMT_X8R8G8B8) return G7_3D_RT_FMT_XRGB8;
    if (fmt == D3DDDIFMT_D24S8)    return G7_3D_RT_FMT_D24S8;
    if (fmt == D3DDDIFMT_D24X8 || fmt == D3DDDIFMT_D16 || fmt == D3DDDIFMT_D16_LOCKABLE)
        return G7_3D_RT_FMT_D32F;
    return G7_3D_RT_FMT_NONE;
}

static UINT32 umd_r3d_alloc_res_id(G7_DEVICE *dev) {
    UINT32 id = dev->r3d.next_res_id++;
    if (id == 0u || id >= 0xFFFFFF00u) {
        dev->r3d.next_res_id = 0x10001u;
        id = 0x10000u;
    }
    return id;
}

static BOOLEAN umd_r3d_emit_bind_rt(G7_DEVICE *dev, G7_RESOURCE *rt, UINT rt_sub_idx,
                                    G7_RESOURCE *ds, UINT ds_sub_idx, BOOLEAN load_color) {
    G7_SUBRES *rt_s = rt ? &rt->subs[rt_sub_idx] : NULL;
    G7_SUBRES *ds_s = ds ? &ds->subs[ds_sub_idx] : NULL;

    UINT32 ds_id = 0u;
    if (ds) {
        if (ds->r3d_res_id == 0u)
            ds->r3d_res_id = umd_r3d_alloc_res_id(dev);
        ds_id = ds->r3d_res_id;
    }

    D3DKMT_HANDLE rt_h = (rt_s && rt_s->has_km_alloc) ? rt_s->hAllocation : 0u;
    UINT8 want_srgb = (dev->state.rs[D3DDDIRS_SRGBWRITEENABLE] != 0u) ? 1u : 0u;
    if (dev->r3d.bound_rt_alloc == rt_h && dev->r3d.bound_ds_id == ds_id &&
        dev->r3d.bound_rt_srgb == want_srgb &&
        (!rt_s || !rt_s->r3d_cpu_dirty))
        return TRUE;

    G7_3D_CMD_BIND_RT cmd;
    umd_zero(&cmd, sizeof(cmd));
    cmd.hdr.opcode = G7_3D_OP_BIND_RT;
    cmd.hdr.size_bytes = (UINT16)sizeof(cmd);

    UINT32 reloc_flags = G7_R3D_RELOC_FLAG_WRITE;
    if (rt_s && rt_h) {
        if (rt->r3d_res_id == 0u)
            rt->r3d_res_id = umd_r3d_alloc_res_id(dev);
        cmd.color.surf_id = rt->r3d_res_id;
        cmd.color.w = rt_s->width;
        cmd.color.h = rt_s->height;
        cmd.color.pitch = rt_s->pitch;
        cmd.color.fmt = umd_r3d_rt_fmt(rt->format);
        cmd.color.flags = G7_3D_RT_FLAG_STORE;
        if (load_color)
            cmd.color.flags |= G7_3D_RT_FLAG_LOAD;
        if ((dev->r3d.caps & G7_3D_CAP_SHARED_VM_WITH_2D) != 0u)
            cmd.color.flags |= G7_3D_RT_FLAG_SHARED_2D;
        if (rt_s->r3d_cpu_dirty && load_color) {
            cmd.color.flags |= G7_3D_RT_FLAG_CPU_DIRTY;
            reloc_flags |= G7_R3D_RELOC_FLAG_READ;
        }
        if (dev->state.rs[D3DDDIRS_SRGBWRITEENABLE] != 0u)
            cmd.color.flags |= G7_3D_RT_FLAG_SRGB;
    }

    if (ds_s && ds_id) {
        cmd.depth.surf_id = ds_id;
        cmd.depth.w = ds_s->width;
        cmd.depth.h = ds_s->height;
        cmd.depth.pitch = 0u; /* GPU-tiled Z32F / D24S8 */
        cmd.depth.fmt = umd_r3d_rt_fmt(ds->format);
        cmd.depth.flags = G7_3D_RT_FLAG_LOAD | G7_3D_RT_FLAG_STORE;
    }

    UINT32 op_off = 0u;
    if (!umd_r3d_emit_raw_op(dev, &cmd, sizeof(cmd), &op_off))
        return FALSE;

    if (rt_s && rt_h) {
        if (!umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_BIND_RT, color.gpa),
                               rt_h, 0u, rt_s->byte_size, reloc_flags))
            return FALSE;
        rt_s->r3d_cpu_dirty = FALSE;
        rt_s->r3d_gpu_dirty = TRUE;
        rt->r3d_cpu_ver++;
        dev->r3d.last_dst = rt_h;
    }

    dev->r3d.bound_rt_alloc = rt_h;
    dev->r3d.bound_ds_id = ds_id;
    dev->r3d.bound_rt_srgb = want_srgb;
    return TRUE;
}

static BOOLEAN umd_r3d_try_clear(G7_DEVICE *dev, CONST D3DDDIARG_CLEAR *pData,
                                 UINT NumRect, CONST RECT *pRect, HRESULT *out_hr) {
    if (!dev || !pData || (dev->r3d.caps & G7_3D_CAP_RENDER3D) == 0u)
        return FALSE;

    BOOLEAN clear_color = (pData->Flags & D3DCLEAR_TARGET) ? TRUE : FALSE;
    BOOLEAN clear_z = (pData->Flags & D3DCLEAR_ZBUFFER) ? TRUE : FALSE;
    BOOLEAN clear_s = (pData->Flags & D3DCLEAR_STENCIL) ? TRUE : FALSE;
    if (!clear_color && !clear_z && !clear_s)
        return FALSE;

    /* Preserve 128x128 legacy triangle / Accel2D color-only clears. */
    if (!clear_z && !clear_s && dev->rt0 &&
        dev->rt0->subs[dev->rt0_sub].width == 128u &&
        dev->rt0->subs[dev->rt0_sub].height == 128u)
        return FALSE;

    if ((clear_z || clear_s) && (dev->r3d.caps & G7_3D_CAP_DEPTH_STENCIL) == 0u)
        return FALSE;

    G7_RESOURCE *rt = clear_color ? dev->rt0 : NULL;
    G7_RESOURCE *ds = (clear_z || clear_s) ? dev->ds : NULL;

    /* For depth/stencil-only clears, keep dev->rt0 bound with load_color=TRUE
     * when it is a valid resident/unlocked 32-bit RT whose dimensions match ds,
     * so the render pass preserves color via BG_LOAD + valid PBE EOT_STORE
     * instead of encoding a null-color PBE pass. */
    if (!clear_color && ds && dev->rt0 &&
        dev->rt0_sub < dev->rt0->surf_count && !dev->rt0->is_volume &&
        umd_is_color32_format(dev->rt0->format) &&
        dev->ds_sub < ds->surf_count && ds->is_depth_stencil) {
        G7_SUBRES *rs = &dev->rt0->subs[dev->rt0_sub];
        G7_SUBRES *dss = &ds->subs[dev->ds_sub];
        if (rs->has_km_alloc && !rs->app_locked &&
            rs->width > 0u && rs->width <= G7_3D_MAX_WIDTH &&
            rs->height > 0u && rs->height <= G7_3D_MAX_HEIGHT &&
            dss->width >= rs->width && dss->height >= rs->height) {
            rt = dev->rt0;
        }
    }

    if (rt) {
        if (dev->rt0_sub >= rt->surf_count || rt->is_volume ||
            !umd_is_color32_format(rt->format))
            return FALSE;
        G7_SUBRES *rs = &rt->subs[dev->rt0_sub];
        if (!rs->has_km_alloc || rs->app_locked ||
            rs->width == 0u || rs->width > G7_3D_MAX_WIDTH ||
            rs->height == 0u || rs->height > G7_3D_MAX_HEIGHT)
            return FALSE;
    }
    if (ds) {
        if (dev->ds_sub >= ds->surf_count || !ds->is_depth_stencil)
            return FALSE;
        G7_SUBRES *dss = &ds->subs[dev->ds_sub];
        if (dss->app_locked || dss->width == 0u || dss->width > G7_3D_MAX_WIDTH ||
            dss->height == 0u || dss->height > G7_3D_MAX_HEIGHT)
            return FALSE;
        if (rt && (dss->width < rt->subs[dev->rt0_sub].width ||
                   dss->height < rt->subs[dev->rt0_sub].height))
            return FALSE;
    }

    UINT32 d_bits = umd_r3d_f32_bits(pData->FillDepth);
    if (clear_z && (!g7_3d_f32_bits_le(G7_3D_F32_ZERO, d_bits) ||
                    !g7_3d_f32_bits_le(d_bits, G7_3D_F32_ONE)))
        return FALSE;

    UINT32 target_w = rt ? rt->subs[dev->rt0_sub].width : ds->subs[dev->ds_sub].width;
    UINT32 target_h = rt ? rt->subs[dev->rt0_sub].height : ds->subs[dev->ds_sub].height;
    RECT bounds = { 0, 0, (LONG)target_w, (LONG)target_h };
    if (dev->state.has_viewport) {
        RECT vp = {
            (LONG)dev->state.viewport.X,
            (LONG)dev->state.viewport.Y,
            (LONG)(dev->state.viewport.X + dev->state.viewport.Width),
            (LONG)(dev->state.viewport.Y + dev->state.viewport.Height),
        };
        if (!umd_clip_rect(vp, 0, 0, (LONG)target_w, (LONG)target_h, &bounds)) {
            *out_hr = S_OK;
            return TRUE;
        }
    }
    if (dev->state.rs[D3DDDIRS_SCISSORTESTENABLE] && dev->state.has_scissor) {
        if (!umd_clip_rect(dev->state.scissor, bounds.left, bounds.top,
                           bounds.right, bounds.bottom, &bounds)) {
            *out_hr = S_OK;
            return TRUE;
        }
    }

    G7_SUBRES *ds_sub = ds ? &ds->subs[dev->ds_sub] : NULL;
    BOOLEAN ds_has_s = (ds && umd_depth_has_stencil(ds->format)) ? TRUE : FALSE;
    BOOLEAN ds_full_rect = (ds_sub != NULL) && (NumRect == 0u || !pRect) &&
                           bounds.left == 0 && bounds.top == 0 &&
                           bounds.right == (LONG)ds_sub->width &&
                           bounds.bottom == (LONG)ds_sub->height;
    BOOLEAN ds_full_reset = ds_full_rect && clear_z && (!ds_has_s || clear_s);

    /* Never split a depth-stencil surface between CPU and GPU: if CPU owns
     * authoritative DS state, reject partial clears back to CPU until a full
     * Z(+S) clear resets both GPU and CPU DS cleanly. */
    if (ds_sub && ds_sub->r3d_cpu_dirty && !ds_full_reset)
        return FALSE;

    UINT32 rect_cnt = (NumRect == 0u || !pRect) ? 1u : NumRect;
    if (rect_cnt > 64u) {
        if (ds_sub) {
            ds_sub->r3d_cpu_dirty = TRUE;
            ds_sub->r3d_gpu_dirty = FALSE;
        }
        return FALSE;
    }

    UINT32 need_ops = 1u + rect_cnt;
    UINT32 need_bytes = (UINT32)sizeof(G7_3D_CMD_BIND_RT) + rect_cnt * (UINT32)sizeof(G7_3D_CMD_CLEAR);
    if (dev->r3d.op_count + need_ops > G7_3D_MAX_OPS_PER_BATCH ||
        dev->r3d.op_bytes + need_bytes > G7_RENDER_3D_MAX_OP_BYTES ||
        dev->r3d.reloc_count + 2u > G7_RENDER_3D_MAX_RELOCS ||
        dev->r3d.alloc_count + 2u > G7_RENDER_3D_MAX_ALLOCS) {
        if (FAILED(umd_r3d_flush_batch(dev))) {
            if (ds_sub) {
                ds_sub->r3d_cpu_dirty = TRUE;
                ds_sub->r3d_gpu_dirty = FALSE;
            }
            return FALSE;
        }
    }

    BOOLEAN full_clear = (NumRect == 0u || !pRect) &&
                         bounds.left == 0 && bounds.top == 0 &&
                         bounds.right == (LONG)target_w && bounds.bottom == (LONG)target_h;

    if (!umd_r3d_emit_bind_rt(dev, rt, dev->rt0_sub, ds, dev->ds_sub,
                              (!clear_color || !full_clear) ? TRUE : FALSE)) {
        if (ds_sub) {
            ds_sub->r3d_cpu_dirty = TRUE;
            ds_sub->r3d_gpu_dirty = FALSE;
        }
        return FALSE;
    }

    UINT32 cflags = (clear_color ? G7_3D_CLEAR_COLOR : 0u) |
                    (clear_z ? G7_3D_CLEAR_DEPTH : 0u) |
                    (clear_s ? G7_3D_CLEAR_STENCIL : 0u);
    UINT32 color = (UINT32)pData->FillColor;
    if (rt && rt->format == D3DDDIFMT_X8R8G8B8)
        color |= 0xFF000000u;

    if (NumRect == 0u || !pRect) {
        G7_3D_CMD_CLEAR cmd;
        umd_zero(&cmd, sizeof(cmd));
        cmd.hdr.opcode = G7_3D_OP_CLEAR;
        cmd.hdr.size_bytes = (UINT16)sizeof(cmd);
        cmd.hdr.flags = cflags | (full_clear ? 0u : G7_3D_CLEAR_USE_RECT);
        cmd.color_argb = color;
        cmd.depth_f32_bits = d_bits;
        cmd.stencil_u8 = (UINT8)(pData->FillStencil & 0xFFu);
        if (!full_clear) {
            cmd.rect_x = (UINT32)bounds.left;
            cmd.rect_y = (UINT32)bounds.top;
            cmd.rect_w = (UINT32)(bounds.right - bounds.left);
            cmd.rect_h = (UINT32)(bounds.bottom - bounds.top);
        }
        if (!umd_r3d_emit_raw_op(dev, &cmd, sizeof(cmd), NULL))
            return FALSE;
        if (ds_sub && ds_sub->sys_ptr) {
            RECT dsr;
            if (umd_clip_rect(bounds, 0, 0, (LONG)ds_sub->width, (LONG)ds_sub->height, &dsr))
                umd_depth_clear_rect((UINT8 *)ds_sub->sys_ptr, ds_sub->pitch, ds->format,
                                     dsr, clear_z, pData->FillDepth,
                                     clear_s, pData->FillStencil);
        }
    } else {
        for (UINT i = 0u; i < NumRect; ++i) {
            RECT r;
            if (!umd_clip_rect(pRect[i], bounds.left, bounds.top,
                               bounds.right, bounds.bottom, &r))
                continue;
            G7_3D_CMD_CLEAR cmd;
            umd_zero(&cmd, sizeof(cmd));
            cmd.hdr.opcode = G7_3D_OP_CLEAR;
            cmd.hdr.size_bytes = (UINT16)sizeof(cmd);
            cmd.hdr.flags = cflags | G7_3D_CLEAR_USE_RECT;
            cmd.color_argb = color;
            cmd.depth_f32_bits = d_bits;
            cmd.stencil_u8 = (UINT8)(pData->FillStencil & 0xFFu);
            cmd.rect_x = (UINT32)r.left;
            cmd.rect_y = (UINT32)r.top;
            cmd.rect_w = (UINT32)(r.right - r.left);
            cmd.rect_h = (UINT32)(r.bottom - r.top);
            if (!umd_r3d_emit_raw_op(dev, &cmd, sizeof(cmd), NULL))
                return FALSE;
            if (ds_sub && ds_sub->sys_ptr) {
                RECT dsr;
                if (umd_clip_rect(r, 0, 0, (LONG)ds_sub->width, (LONG)ds_sub->height, &dsr))
                    umd_depth_clear_rect((UINT8 *)ds_sub->sys_ptr, ds_sub->pitch, ds->format,
                                         dsr, clear_z, pData->FillDepth,
                                         clear_s, pData->FillStencil);
            }
        }
    }

    if (ds_sub) {
        ds_sub->r3d_cpu_dirty = FALSE;
        ds_sub->r3d_gpu_dirty = TRUE;
    }

    *out_hr = S_OK;
    return TRUE;
}

#endif /* G7_UMD_RENDER3D_CORE */

/* ============================================================================
 * Phase 3: General 3D Draw Encoder (included in umd_raster.inc)
 * ============================================================================ */
#ifdef G7_UMD_RENDER3D_DRAW
#undef G7_UMD_RENDER3D_DRAW

static UINT8 umd_r3d_map_cmp(UINT d3d_cmp) {
    if (d3d_cmp < D3DCMP_NEVER || d3d_cmp > D3DCMP_ALWAYS)
        return G7_3D_CMP_ALWAYS;
    return (UINT8)(d3d_cmp - 1u);
}

static UINT8 umd_r3d_map_stencil_op(UINT d3d_op) {
    switch (d3d_op) {
    case D3DSTENCILOP_KEEP:    return G7_3D_STENCIL_KEEP;
    case D3DSTENCILOP_ZERO:    return G7_3D_STENCIL_ZERO;
    case D3DSTENCILOP_REPLACE: return G7_3D_STENCIL_REPLACE;
    case D3DSTENCILOP_INCRSAT: return G7_3D_STENCIL_INCRSAT;
    case D3DSTENCILOP_DECRSAT: return G7_3D_STENCIL_DECRSAT;
    case D3DSTENCILOP_INVERT:  return G7_3D_STENCIL_INVERT;
    case D3DSTENCILOP_INCR:    return G7_3D_STENCIL_INCRWRAP;
    case D3DSTENCILOP_DECR:    return G7_3D_STENCIL_DECRWRAP;
    default:                   return G7_3D_STENCIL_KEEP;
    }
}

static UINT8 umd_r3d_map_blend(UINT d3d_b) {
    switch (d3d_b) {
    case D3DBLEND_ZERO:           return G7_3D_BLEND_ZERO;
    case D3DBLEND_ONE:            return G7_3D_BLEND_ONE;
    case D3DBLEND_SRCCOLOR:       return G7_3D_BLEND_SRCCOLOR;
    case D3DBLEND_INVSRCCOLOR:    return G7_3D_BLEND_INVSRCCOLOR;
    case D3DBLEND_SRCALPHA:       return G7_3D_BLEND_SRCALPHA;
    case D3DBLEND_INVSRCALPHA:    return G7_3D_BLEND_INVSRCALPHA;
    case D3DBLEND_DESTALPHA:      return G7_3D_BLEND_DESTALPHA;
    case D3DBLEND_INVDESTALPHA:   return G7_3D_BLEND_INVDESTALPHA;
    case D3DBLEND_DESTCOLOR:      return G7_3D_BLEND_DESTCOLOR;
    case D3DBLEND_INVDESTCOLOR:   return G7_3D_BLEND_INVDESTCOLOR;
    case D3DBLEND_SRCALPHASAT:    return G7_3D_BLEND_SRCALPHASAT;
    case D3DBLEND_BLENDFACTOR:    return G7_3D_BLEND_FACTOR;
    case D3DBLEND_INVBLENDFACTOR: return G7_3D_BLEND_INVFACTOR;
    default:                      return 0xFFu;
    }
}

static UINT8 umd_r3d_map_blend_op(UINT d3d_op) {
    switch (d3d_op) {
    case D3DBLENDOP_ADD:         return G7_3D_BLENDOP_ADD;
    case D3DBLENDOP_SUBTRACT:    return G7_3D_BLENDOP_SUBTRACT;
    case D3DBLENDOP_REVSUBTRACT: return G7_3D_BLENDOP_REVSUBTRACT;
    case D3DBLENDOP_MIN:         return G7_3D_BLENDOP_MIN;
    case D3DBLENDOP_MAX:         return G7_3D_BLENDOP_MAX;
    default:                     return 0xFFu;
    }
}

static UINT32 umd_r3d_map_tex_fmt(D3DDDIFORMAT fmt) {
    switch (fmt) {
    case D3DDDIFMT_A8R8G8B8: return G7_3D_TEX_FMT_BGRA8;
    case D3DDDIFMT_X8R8G8B8: return G7_3D_TEX_FMT_XRGB8;
    case D3DDDIFMT_L8:       return G7_3D_TEX_FMT_L8;
    case D3DDDIFMT_A8:       return G7_3D_TEX_FMT_A8;
    case D3DDDIFMT_DXT1:     return G7_3D_TEX_FMT_DXT1;
    case D3DDDIFMT_DXT2:
    case D3DDDIFMT_DXT3:     return G7_3D_TEX_FMT_DXT3;
    case D3DDDIFMT_DXT4:
    case D3DDDIFMT_DXT5:     return G7_3D_TEX_FMT_DXT5;
    default:                 return 0u;
    }
}

static UINT8 umd_r3d_map_addr(UINT a) {
    switch (a) {
    case D3DTADDRESS_CLAMP:  return G7_3D_ADDR_CLAMP;
    case D3DTADDRESS_WRAP:   return G7_3D_ADDR_WRAP;
    case D3DTADDRESS_MIRROR: return G7_3D_ADDR_MIRROR;
    case D3DTADDRESS_BORDER: return G7_3D_ADDR_BORDER;
    default:                 return G7_3D_ADDR_WRAP;
    }
}

typedef struct {
    UINT32  mask;
    UINT32  canon_stride;
    BOOLEAN needs_repack;
    UINT32  pos_off, pos_sz, dst_pos_sz;
    UINT32  norm_off, norm_sz, dst_norm_sz;
    UINT32  diff_off, diff_sz, dst_diff_sz;
    UINT32  spec_off, spec_sz, dst_spec_sz;
    UINT32  tex_off[8], tex_sz[8];
    UINT32  dst_tex_sz;
} G7_R3D_VDECL_PLAN;

/* Exact mirror of firmware sm2_decode_vdecl_layout(mask, stride). */
static void umd_r3d_decode_fw_layout(UINT32 mask, UINT32 stride,
                                     UINT32 *out_pos, UINT32 *out_norm,
                                     UINT32 *out_diff, UINT32 *out_spec,
                                     UINT32 *out_tex, UINT32 *out_total) {
    BOOLEAN has_rhw  = ((mask & G7_3D_VDECL_RHW) != 0u) ? TRUE : FALSE;
    BOOLEAN has_pos  = (!has_rhw && (mask & G7_3D_VDECL_POS) != 0u) ? TRUE : FALSE;
    BOOLEAN has_norm = ((mask & G7_3D_VDECL_NORMAL) != 0u) ? TRUE : FALSE;
    BOOLEAN has_diff = ((mask & G7_3D_VDECL_DIFFUSE) != 0u) ? TRUE : FALSE;
    BOOLEAN has_spec = ((mask & G7_3D_VDECL_SPECULAR) != 0u) ? TRUE : FALSE;
    UINT32 n_tex = 0u;
    for (UINT32 t = 0u; t < 8u; ++t) {
        if ((mask & (G7_3D_VDECL_TEX0 << t)) != 0u)
            n_tex++;
    }

    UINT32 exp_pos  = has_rhw ? 16u : (has_pos ? 12u : 0u);
    UINT32 exp_norm = has_norm ? 12u : 0u;
    UINT32 exp_diff = has_diff ? 4u : 0u;
    UINT32 exp_spec = has_spec ? 4u : 0u;
    UINT32 exp_tex  = 8u;

    UINT32 base = exp_pos + exp_norm + exp_diff + exp_spec + n_tex * 8u;
    if (stride > base) {
        UINT32 extra = stride - base;
        if (has_diff && extra == 12u) {
            exp_diff = 16u;
        } else if (has_pos && has_diff && extra == 16u) {
            exp_pos = 16u;
            exp_diff = 16u;
        } else if (n_tex > 0u && extra == n_tex * 4u) {
            exp_tex = 12u;
        } else if (n_tex > 0u && extra == n_tex * 8u) {
            exp_tex = 16u;
        } else if (has_pos && extra == 4u) {
            exp_pos = 16u;
        } else if (has_diff && n_tex > 0u && extra == 12u + n_tex * 8u) {
            exp_diff = 16u;
            exp_tex = 16u;
        } else if (has_pos && has_norm && has_diff && extra == 20u) {
            exp_pos = 16u;
            exp_norm = 16u;
            exp_diff = 16u;
        } else if (has_pos && n_tex > 0u && extra == 4u + n_tex * 8u) {
            exp_pos = 16u;
            exp_tex = 16u;
        }
    }

    *out_pos   = exp_pos;
    *out_norm  = exp_norm;
    *out_diff  = exp_diff;
    *out_spec  = exp_spec;
    *out_tex   = n_tex ? exp_tex : 0u;
    *out_total = exp_pos + exp_norm + exp_diff + exp_spec + n_tex * exp_tex;
}

static BOOLEAN umd_r3d_build_vdecl_mask(const G7_PIPELINE_STATE *st, const G7_VLAYOUT *vl,
                                        UINT32 stride, G7_R3D_VDECL_PLAN *plan) {
    if (!st || !vl || !plan || stride < 4u || stride > G7_3D_MAX_VERTEX_STRIDE ||
        (stride & 3u) != 0u)
        return FALSE;
    if (!vl->use_vs && (!vl->has_pos || vl->pos_stream != 0u || vl->has_fog))
        return FALSE;

    G7_VDECL_ELEM fvf_elems[G7_MAX_VDECL_ELEMENTS];
    const G7_VDECL_ELEM *elems = NULL;
    UINT count = 0u;
    if (st->vdecl) {
        elems = st->vdecl->elems;
        count = st->vdecl->count;
    } else if (st->use_fvf) {
        if (!umd_build_fvf_elems(st->fvf, fvf_elems, &count))
            return FALSE;
        elems = fvf_elems;
    } else {
        return FALSE;
    }
    if (count == 0u)
        return FALSE;

    umd_zero(plan, sizeof(*plan));
    UINT32 mask = 0u;
    UINT32 max_tex_sz = 0u;

    for (UINT i = 0u; i < count; ++i) {
        const G7_VDECL_ELEM *e = &elems[i];
        if (e->stream != 0u)
            return FALSE;
        UINT32 elem_sz = umd_decl_type_size(e->type);
        if (elem_sz == 0u || (e->offset & 3u) != 0u ||
            e->offset > stride || elem_sz > stride - e->offset)
            return FALSE;

        /* Accept canonical float/D3DCOLOR elements including DWM POSITION(FLOAT2/3/4)
         * + TEX0..TEX7(FLOAT1/2/3/4) + COLOR0(D3DCOLOR/FLOAT4) in any order or stride. */
        if (e->usage == D3DDECLUSAGE_POSITION && e->usage_index == 0u) {
            if ((mask & (G7_3D_VDECL_POS | G7_3D_VDECL_RHW)) != 0u)
                return FALSE;
            if (e->type != D3DDECLTYPE_FLOAT2 && e->type != D3DDECLTYPE_FLOAT3 &&
                e->type != D3DDECLTYPE_FLOAT4)
                return FALSE;
            mask |= G7_3D_VDECL_POS;
            plan->pos_off = e->offset;
            plan->pos_sz = elem_sz;
        } else if (e->usage == D3DDECLUSAGE_POSITIONT && e->usage_index == 0u) {
            if ((mask & (G7_3D_VDECL_POS | G7_3D_VDECL_RHW)) != 0u)
                return FALSE;
            if (e->type != D3DDECLTYPE_FLOAT4)
                return FALSE;
            mask |= G7_3D_VDECL_RHW;
            plan->pos_off = e->offset;
            plan->pos_sz = elem_sz;
        } else if (e->usage == D3DDECLUSAGE_NORMAL && e->usage_index == 0u) {
            if ((mask & G7_3D_VDECL_NORMAL) != 0u)
                return FALSE;
            if (e->type != D3DDECLTYPE_FLOAT3 && e->type != D3DDECLTYPE_FLOAT4)
                return FALSE;
            mask |= G7_3D_VDECL_NORMAL;
            plan->norm_off = e->offset;
            plan->norm_sz = elem_sz;
        } else if (e->usage == D3DDECLUSAGE_COLOR && e->usage_index == 0u) {
            if ((mask & G7_3D_VDECL_DIFFUSE) != 0u)
                return FALSE;
            if (e->type != D3DDECLTYPE_D3DCOLOR && e->type != D3DDECLTYPE_FLOAT4)
                return FALSE;
            mask |= G7_3D_VDECL_DIFFUSE;
            plan->diff_off = e->offset;
            plan->diff_sz = elem_sz;
        } else if (e->usage == D3DDECLUSAGE_COLOR && e->usage_index == 1u) {
            if ((mask & G7_3D_VDECL_SPECULAR) != 0u)
                return FALSE;
            if (e->type != D3DDECLTYPE_D3DCOLOR)
                return FALSE;
            mask |= G7_3D_VDECL_SPECULAR;
            plan->spec_off = e->offset;
            plan->spec_sz = elem_sz;
        } else if (e->usage == D3DDECLUSAGE_TEXCOORD && e->usage_index < 8u) {
            UINT32 tbit = G7_3D_VDECL_TEX0 << e->usage_index;
            if ((mask & tbit) != 0u)
                return FALSE;
            if (e->type != D3DDECLTYPE_FLOAT1 && e->type != D3DDECLTYPE_FLOAT2 &&
                e->type != D3DDECLTYPE_FLOAT3 && e->type != D3DDECLTYPE_FLOAT4)
                return FALSE;
            mask |= tbit;
            plan->tex_off[e->usage_index] = e->offset;
            plan->tex_sz[e->usage_index] = elem_sz;
            if (elem_sz > max_tex_sz)
                max_tex_sz = elem_sz;
        } else {
            return FALSE;
        }
    }

    if ((mask & (G7_3D_VDECL_POS | G7_3D_VDECL_RHW)) == 0u)
        return FALSE;

    BOOLEAN has_rhw  = ((mask & G7_3D_VDECL_RHW) != 0u) ? TRUE : FALSE;
    BOOLEAN has_pos  = (!has_rhw && (mask & G7_3D_VDECL_POS) != 0u) ? TRUE : FALSE;
    BOOLEAN has_norm = ((mask & G7_3D_VDECL_NORMAL) != 0u) ? TRUE : FALSE;
    BOOLEAN has_diff = ((mask & G7_3D_VDECL_DIFFUSE) != 0u) ? TRUE : FALSE;
    BOOLEAN has_spec = ((mask & G7_3D_VDECL_SPECULAR) != 0u) ? TRUE : FALSE;
    UINT32 n_tex = 0u;
    for (UINT32 t = 0u; t < 8u; ++t) {
        if ((mask & (G7_3D_VDECL_TEX0 << t)) != 0u)
            n_tex++;
    }

    /* Fast path: check if input already matches firmware's exact canonical layout. */
    UINT32 fw_pos = 0u, fw_norm = 0u, fw_diff = 0u, fw_spec = 0u, fw_tex = 0u, fw_tot = 0u;
    umd_r3d_decode_fw_layout(mask, stride, &fw_pos, &fw_norm, &fw_diff, &fw_spec, &fw_tex, &fw_tot);
    if (fw_tot <= stride) {
        BOOLEAN exact = TRUE;
        UINT32 off = 0u;
        if (has_rhw || has_pos) {
            if (plan->pos_off != off || plan->pos_sz != fw_pos) exact = FALSE;
            off += fw_pos;
        }
        if (has_norm) {
            if (plan->norm_off != off || plan->norm_sz != fw_norm) exact = FALSE;
            off += fw_norm;
        }
        if (has_diff) {
            if (plan->diff_off != off || plan->diff_sz != fw_diff) exact = FALSE;
            off += fw_diff;
        }
        if (has_spec) {
            if (plan->spec_off != off || plan->spec_sz != fw_spec) exact = FALSE;
            off += fw_spec;
        }
        for (UINT32 t = 0u; t < 8u; ++t) {
            if ((mask & (G7_3D_VDECL_TEX0 << t)) != 0u) {
                if (plan->tex_off[t] != off || plan->tex_sz[t] != fw_tex) exact = FALSE;
                off += fw_tex;
            }
        }
        if (exact) {
            plan->mask = mask;
            plan->canon_stride = stride;
            plan->needs_repack = FALSE;
            plan->dst_pos_sz = fw_pos;
            plan->dst_norm_sz = fw_norm;
            plan->dst_diff_sz = fw_diff;
            plan->dst_spec_sz = fw_spec;
            plan->dst_tex_sz = fw_tex;
            return TRUE;
        }
    }

    /* Generalized repack path for DWM / arbitrary strides / out-of-order elements /
     * FLOAT2 position / mixed texcoord widths: find the smallest canonical stride
     * unambiguously decoded by firmware sm2_decode_vdecl_layout(). */
    UINT32 need_pos  = has_rhw ? 16u : ((plan->pos_sz == 16u) ? 16u : 12u);
    UINT32 need_norm = has_norm ? ((plan->norm_sz == 16u) ? 16u : 12u) : 0u;
    UINT32 need_diff = has_diff ? ((plan->diff_sz == 16u) ? 16u : 4u) : 0u;
    UINT32 need_spec = has_spec ? 4u : 0u;
    UINT32 need_tex  = (n_tex > 0u)
                           ? ((max_tex_sz > 12u) ? 16u : ((max_tex_sz > 8u) ? 12u : 8u))
                           : 0u;

    UINT32 base = (has_rhw ? 16u : (has_pos ? 12u : 0u)) +
                  (has_norm ? 12u : 0u) +
                  (has_diff ? 4u : 0u) +
                  (has_spec ? 4u : 0u) +
                  n_tex * 8u;
    UINT32 cand_extras[10] = {
        0u,
        4u,
        12u,
        16u,
        20u,
        n_tex * 4u,
        n_tex * 8u,
        4u + n_tex * 8u,
        12u + n_tex * 8u,
        16u + n_tex * 8u
    };

    UINT32 best_stride = 0xFFFFFFFFu;
    UINT32 best_pos = 0u, best_norm = 0u, best_diff = 0u, best_spec = 0u, best_tex = 0u;
    for (UINT32 ci = 0u; ci < 10u; ++ci) {
        UINT32 cand = base + cand_extras[ci];
        if (cand > G7_3D_MAX_VERTEX_STRIDE || cand >= best_stride)
            continue;
        UINT32 dp = 0u, dn = 0u, dd = 0u, ds = 0u, dt = 0u, dtot = 0u;
        umd_r3d_decode_fw_layout(mask, cand, &dp, &dn, &dd, &ds, &dt, &dtot);
        if (dtot != cand)
            continue;
        if (dp < need_pos || dn < need_norm || dd < need_diff || ds < need_spec ||
            (n_tex > 0u && dt < need_tex))
            continue;
        best_stride = cand;
        best_pos = dp;
        best_norm = dn;
        best_diff = dd;
        best_spec = ds;
        best_tex = dt;
    }

    if (best_stride == 0xFFFFFFFFu)
        return FALSE;

    plan->mask = mask;
    plan->canon_stride = best_stride;
    plan->needs_repack = TRUE;
    plan->dst_pos_sz = best_pos;
    plan->dst_norm_sz = best_norm;
    plan->dst_diff_sz = best_diff;
    plan->dst_spec_sz = best_spec;
    plan->dst_tex_sz = best_tex;
    return TRUE;
}

static BOOLEAN umd_r3d_stage_repack_vb(G7_DEVICE *dev, const G7_R3D_VDECL_PLAN *plan,
                                       const UINT8 *src, UINT32 src_stride,
                                       UINT32 num_verts, UINT32 *out_off) {
    UINT32 dst_stride = plan->canon_stride;
    UINT32 total = num_verts * dst_stride;
    if (total == 0u || !dev->r3d.staging_cpu)
        return FALSE;
    UINT32 aligned = (total + 15u) & ~15u;
    if (aligned > dev->r3d.stage_cap || dev->r3d.staging_used > dev->r3d.stage_cap - aligned)
        return FALSE;

    UINT32 base_off = dev->r3d.staging_used;
    UINT8 *dst_base = dev->r3d.staging_cpu + base_off;
    BOOLEAN has_pos  = ((plan->mask & (G7_3D_VDECL_POS | G7_3D_VDECL_RHW)) != 0u) ? TRUE : FALSE;
    BOOLEAN has_norm = ((plan->mask & G7_3D_VDECL_NORMAL) != 0u) ? TRUE : FALSE;
    BOOLEAN has_diff = ((plan->mask & G7_3D_VDECL_DIFFUSE) != 0u) ? TRUE : FALSE;
    BOOLEAN has_spec = ((plan->mask & G7_3D_VDECL_SPECULAR) != 0u) ? TRUE : FALSE;
    UINT32 one_f32 = G7_3D_F32_ONE;
    UINT32 zero_f32 = G7_3D_F32_ZERO;

    for (UINT32 v = 0u; v < num_verts; ++v) {
        const UINT8 *sv = src + (SIZE_T)v * src_stride;
        UINT8 *dv = dst_base + (SIZE_T)v * dst_stride;
        UINT32 off = 0u;
        if (has_pos) {
            umd_copy(dv + off, sv + plan->pos_off, plan->pos_sz);
            if (plan->pos_sz < plan->dst_pos_sz) {
                for (UINT32 pad = plan->pos_sz; pad < plan->dst_pos_sz; pad += 4u) {
                    UINT32 fill = (pad == 12u) ? one_f32 : zero_f32;
                    umd_copy(dv + off + pad, &fill, 4u);
                }
            }
            off += plan->dst_pos_sz;
        }
        if (has_norm) {
            umd_copy(dv + off, sv + plan->norm_off, plan->norm_sz);
            if (plan->norm_sz < plan->dst_norm_sz)
                umd_zero(dv + off + plan->norm_sz, plan->dst_norm_sz - plan->norm_sz);
            off += plan->dst_norm_sz;
        }
        if (has_diff) {
            if (plan->diff_sz == 4u && plan->dst_diff_sz == 16u) {
                UINT32 c = 0u;
                umd_copy(&c, sv + plan->diff_off, 4u);
                FLOAT rgba[4] = {
                    (FLOAT)((c >> 16u) & 0xFFu) * (1.0f / 255.0f),
                    (FLOAT)((c >>  8u) & 0xFFu) * (1.0f / 255.0f),
                    (FLOAT)( c         & 0xFFu) * (1.0f / 255.0f),
                    (FLOAT)((c >> 24u) & 0xFFu) * (1.0f / 255.0f)
                };
                umd_copy(dv + off, rgba, 16u);
            } else {
                umd_copy(dv + off, sv + plan->diff_off, plan->diff_sz);
            }
            off += plan->dst_diff_sz;
        }
        if (has_spec) {
            umd_copy(dv + off, sv + plan->spec_off, 4u);
            off += 4u;
        }
        for (UINT32 t = 0u; t < 8u; ++t) {
            if ((plan->mask & (G7_3D_VDECL_TEX0 << t)) != 0u) {
                UINT32 ssz = plan->tex_sz[t];
                umd_copy(dv + off, sv + plan->tex_off[t], ssz);
                if (ssz < plan->dst_tex_sz)
                    umd_zero(dv + off + ssz, plan->dst_tex_sz - ssz);
                off += plan->dst_tex_sz;
            }
        }
    }

    if (aligned > total)
        umd_zero(dst_base + total, aligned - total);
    dev->r3d.staging_used = base_off + aligned;
    *out_off = base_off;
    return TRUE;
}

static BOOLEAN umd_r3d_tex_needs_upload(const G7_RESOURCE *tex) {
    return (tex->opened_shared || tex->subs[0].r3d_gpu_dirty ||
            tex->r3d_gpu_ver != tex->r3d_cpu_ver || tex->r3d_res_id == 0u)
               ? TRUE
               : FALSE;
}

static BOOLEAN umd_r3d_pack_tex_to_staging(G7_DEVICE *dev, G7_RESOURCE *tex,
                                           UINT32 tex_kind, UINT32 tex_fmt,
                                           UINT32 *out_stage_off, UINT32 *out_total_bytes) {
    UINT32 faces = (tex_kind == G7_3D_TEX_KIND_CUBE) ? 6u : 1u;
    UINT32 mips = tex->mip_levels ? tex->mip_levels : 1u;
    UINT64 expect64 = 0ull;
    if (!g7_3d_tex_mip_bytes(tex_kind, tex_fmt, tex->subs[0].width, tex->subs[0].height,
                             faces, mips, &expect64) ||
        expect64 == 0ull || expect64 > (UINT64)dev->r3d.stage_cap)
        return FALSE;

    UINT32 total = (UINT32)expect64;
    UINT32 aligned = (total + 15u) & ~15u;
    if (aligned > dev->r3d.stage_cap || dev->r3d.staging_used > dev->r3d.stage_cap - aligned)
        return FALSE;

    UINT32 base_off = dev->r3d.staging_used;
    UINT8 *dst = dev->r3d.staging_cpu + base_off;
    UINT32 cursor = 0u;

    for (UINT32 f = 0u; f < faces; ++f) {
        for (UINT32 m = 0u; m < mips; ++m) {
            UINT sub_idx = f * mips + m;
            if (sub_idx >= tex->surf_count)
                return FALSE;
            G7_MAPPED_SUBRES map;
            if (FAILED(umd_map_subres(dev, tex, sub_idx, TRUE, FALSE, &map)))
                return FALSE;
            UINT row_bytes = umd_format_row_pitch(tex->format, map.width);
            UINT row_count = umd_format_row_count(tex->format, map.height);
            if (row_bytes == 0u || row_count == 0u ||
                (UINT64)cursor + (UINT64)row_bytes * (UINT64)row_count > (UINT64)total) {
                umd_unmap_subres(dev, &map);
                return FALSE;
            }
            const UINT8 *src = (const UINT8 *)map.ptr;
            for (UINT y = 0u; y < row_count; ++y) {
                umd_copy(dst + cursor, src + (SIZE_T)y * (SIZE_T)map.pitch, row_bytes);
                cursor += row_bytes;
            }
            umd_unmap_subres(dev, &map);
        }
    }

    if (aligned > cursor)
        umd_zero(dst + cursor, aligned - cursor);
    dev->r3d.staging_used = base_off + aligned;
    *out_stage_off = base_off;
    *out_total_bytes = total;
    return TRUE;
}

static BOOLEAN umd_r3d_shader_has_flow_control(const UINT32 *code, UINT32 words) {
    if (!code || words < 2u)
        return FALSE;
    UINT32 maj = (code[0] >> 8u) & 0xFFu;
    if (maj < 2u)
        return FALSE;
    UINT32 i = 1u;
    while (i < words) {
        UINT32 tok = code[i];
        UINT32 op = tok & D3DSI_OPCODE_MASK;
        if (op == (UINT32)D3DSIO_END)
            break;
        if (op == (UINT32)D3DSIO_COMMENT) {
            UINT32 clen = (tok & (UINT32)D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
            if (clen >= words - i)
                break;
            i += 1u + clen;
            continue;
        }
        if (op == (UINT32)D3DSIO_IF || op == (UINT32)D3DSIO_IFC ||
            op == (UINT32)D3DSIO_REP || op == (UINT32)D3DSIO_LOOP ||
            op == (UINT32)D3DSIO_CALLNZ || op == (UINT32)D3DSIO_BREAKP) {
            return TRUE;
        }
        UINT32 ilen = (tok & (UINT32)D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (ilen >= words - i)
            break;
        i += 1u + ilen;
    }
    return FALSE;
}

static __declspec(noinline) BOOLEAN
umd_r3d_try_draw(G7_DEVICE *dev, const G7_VLAYOUT *vl,
                 D3DPRIMITIVETYPE prim_type, UINT prim_count,
                 INT64 base_stream0_bytes,
                 BOOLEAN indexed, const VOID *idx_ptr, UINT idx_stride,
                 UINT idx_byte_limit, UINT start_idx_bytes,
                 INT64 non_indexed_start_vert, INT64 base_vertex,
                 HRESULT *out_hr) {
    const G7_PIPELINE_STATE *st = &dev->state;
    BOOLEAN has_sm3 = ((st->vs && st->vs->is_sm3) || (st->ps && st->ps->is_sm3)) ? TRUE : FALSE;

    if ((dev->r3d.caps & G7_3D_CAP_RENDER3D) == 0u) {
        if (has_sm3) {
            *out_hr = D3DDDIERR_NOTAVAILABLE;
            return TRUE;
        }
        return FALSE;
    }

    /* Map primitive type (Render3D v2 supports TRILIST / TRISTRIP / TRIFAN). */
    UINT32 r3d_prim = 0u;
    switch (prim_type) {
    case D3DPT_TRIANGLELIST:  r3d_prim = G7_3D_PRIM_TRILIST;  break;
    case D3DPT_TRIANGLESTRIP: r3d_prim = G7_3D_PRIM_TRISTRIP; break;
    case D3DPT_TRIANGLEFAN:   r3d_prim = G7_3D_PRIM_TRIFAN;   break;
    default:
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }

    UINT32 elem_count = 0u;
    if (!g7_3d_prim_vertex_count(r3d_prim, prim_count, &elem_count)) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }

    /* Validate RT0 and optional DS target. */
    if (!dev->rt0 || dev->rt0_sub >= dev->rt0->surf_count ||
        dev->rt0->is_volume || !umd_is_color32_format(dev->rt0->format)) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }
    G7_SUBRES *rt_sub = &dev->rt0->subs[dev->rt0_sub];
    if (!rt_sub->has_km_alloc || rt_sub->app_locked ||
        rt_sub->width == 0u || rt_sub->width > G7_3D_MAX_WIDTH ||
        rt_sub->height == 0u || rt_sub->height > G7_3D_MAX_HEIGHT) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }

    /* Never intercept legacy 128x128 untextured flat draws without depth/blend/shaders. */
    BOOLEAN use_z = (st->rs[D3DDDIRS_ZENABLE] == D3DZB_TRUE) ? TRUE : FALSE;
    BOOLEAN use_stencil = (st->rs[D3DDDIRS_STENCILENABLE] != 0u) ? TRUE : FALSE;
    BOOLEAN use_blend = (st->rs[D3DDDIRS_ALPHABLENDENABLE] != 0u) ? TRUE : FALSE;
    if ((use_z || use_stencil) && (dev->r3d.caps & G7_3D_CAP_DEPTH_STENCIL) == 0u) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }
    if (use_blend && (dev->r3d.caps & G7_3D_CAP_ALPHA_BLEND) == 0u) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }

    G7_RESOURCE *ds = NULL;
    G7_SUBRES *ds_sub = NULL;
    if ((use_z || use_stencil) && dev->ds && dev->ds_sub < dev->ds->surf_count &&
        dev->ds->is_depth_stencil) {
        G7_SUBRES *dss = &dev->ds->subs[dev->ds_sub];
        if (dss->app_locked || dss->width < rt_sub->width || dss->height < rt_sub->height ||
            dss->width > G7_3D_MAX_WIDTH || dss->height > G7_3D_MAX_HEIGHT) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            return FALSE;
        }
        ds = dev->ds;
        ds_sub = dss;
    }

    BOOLEAN active_stencil = (use_stencil && ds != NULL && umd_depth_has_stencil(ds->format))
                                 ? TRUE
                                 : FALSE;
    BOOLEAN ds_mutates = (ds_sub != NULL &&
                          ((use_z && st->rs[D3DDDIRS_ZWRITEENABLE]) || active_stencil))
                             ? TRUE
                             : FALSE;

    /* Stay coherently on CPU whenever a depth-stencil surface has CPU-authoritative
     * state (until a full Z+S Clear resets GPU and CPU DS together). */
    if (!has_sm3 && ds_sub && ds_sub->r3d_cpu_dirty)
        return FALSE;

    /* Check shader capabilities. */
    if (has_sm3 && (dev->r3d.caps & G7_3D_CAP_SM3_DYNAMIC) == 0u) {
        *out_hr = D3DDDIERR_NOTAVAILABLE;
        return TRUE;
    }
    if ((st->vs || st->ps) && !has_sm3 && (dev->r3d.caps & G7_3D_CAP_SM2_DYNAMIC) == 0u)
        goto sw_fallback;

    /* Render3D runtime compiler targets SM 2.0 (major == 2) straight-line shaders
     * without boolean/integer flow-control (SET_SHADER does not transport bool/const_i).
     * Route SM 1.x shaders (major < 2) and flow-control SM 2.0 shaders cleanly to SW. */
    if (!has_sm3) {
        if (st->vs) {
            UINT32 vs_maj = (st->vs->raw_code && st->vs->raw_words >= 1u)
                                ? ((st->vs->raw_code[0] >> 8u) & 0xFFu)
                                : 0u;
            if (vs_maj < 2u ||
                (st->vs->program.info.flags & G7_SM2_FLAG_HAS_FLOW) != 0u ||
                st->vs->program.info.bool_read_mask != 0u ||
                umd_r3d_shader_has_flow_control(st->vs->raw_code, st->vs->raw_words))
                goto sw_fallback;
        }
        if (st->ps) {
            UINT32 ps_maj = (st->ps->raw_code && st->ps->raw_words >= 1u)
                                ? ((st->ps->raw_code[0] >> 8u) & 0xFFu)
                                : 0u;
            if (ps_maj < 2u ||
                (st->ps->program.info.flags & G7_SM2_FLAG_HAS_FLOW) != 0u ||
                st->ps->program.info.bool_read_mask != 0u ||
                umd_r3d_shader_has_flow_control(st->ps->raw_code, st->ps->raw_words))
                goto sw_fallback;
        }
    }

    /* Check FFP capability gate when no pixel shader is bound:
     * G73D FFP implements single-stage diffuse and stage-0 texture (SELECTARG1 /
     * MODULATE with DIFFUSE/TEXTURE). Legacy multi-stage FFP TSS graphs (multi_ff,
     * eight_ff) and FFP SPECULARENABLE cleanly decline to the software rasterizer. */
    if (!st->ps) {
        if (st->rs[D3DDDIRS_SPECULARENABLE] != 0u)
            goto sw_fallback;
        if (st->tss[1][D3DDDITSS_COLOROP] != D3DTOP_DISABLE ||
            st->tss[1][D3DDDITSS_ALPHAOP] != D3DTOP_DISABLE)
            goto sw_fallback;
        if ((st->tss[0][D3DDDITSS_TEXCOORDINDEX] & 0xFFFFu) != 0u)
            goto sw_fallback;
        {
            UINT cop  = st->tss[0][D3DDDITSS_COLOROP];
            UINT ca1  = st->tss[0][D3DDDITSS_COLORARG1];
            UINT ca2  = st->tss[0][D3DDDITSS_COLORARG2];
            UINT aop  = st->tss[0][D3DDDITSS_ALPHAOP];
            UINT aa1  = st->tss[0][D3DDDITSS_ALPHAARG1];
            UINT aa2  = st->tss[0][D3DDDITSS_ALPHAARG2];
            BOOLEAN has_t0 = (cop != D3DTOP_DISABLE && st->textures[0] != NULL) ? TRUE : FALSE;
            if (!has_t0) {
                BOOLEAN cop_ok = (cop == D3DTOP_DISABLE) ||
                                 (cop == D3DTOP_SELECTARG1 && ca1 == D3DTA_DIFFUSE) ||
                                 (cop == D3DTOP_SELECTARG2 && ca2 == D3DTA_DIFFUSE) ||
                                 (cop == D3DTOP_MODULATE &&
                                  (ca1 == D3DTA_DIFFUSE || ca2 == D3DTA_DIFFUSE));
                BOOLEAN aop_ok = (aop == D3DTOP_DISABLE) ||
                                 (aop == D3DTOP_SELECTARG1 && aa1 == D3DTA_DIFFUSE) ||
                                 (aop == D3DTOP_SELECTARG2 && aa2 == D3DTA_DIFFUSE) ||
                                 (aop == D3DTOP_MODULATE &&
                                  (aa1 == D3DTA_DIFFUSE || aa2 == D3DTA_DIFFUSE));
                if (!cop_ok || !aop_ok)
                    goto sw_fallback;
            } else {
                BOOLEAN cop_ok = (cop == D3DTOP_SELECTARG1 && ca1 == D3DTA_TEXTURE) ||
                                 (cop == D3DTOP_MODULATE &&
                                  ((ca1 == D3DTA_TEXTURE && ca2 == D3DTA_DIFFUSE) ||
                                   (ca1 == D3DTA_DIFFUSE && ca2 == D3DTA_TEXTURE)));
                BOOLEAN aop_ok = (aop == D3DTOP_DISABLE) ||
                                 (aop == D3DTOP_SELECTARG1 &&
                                  (aa1 == D3DTA_TEXTURE || aa1 == D3DTA_DIFFUSE)) ||
                                 (aop == D3DTOP_MODULATE &&
                                  ((aa1 == D3DTA_TEXTURE && aa2 == D3DTA_DIFFUSE) ||
                                   (aa1 == D3DTA_DIFFUSE && aa2 == D3DTA_TEXTURE)));
                if (!cop_ok || !aop_ok)
                    goto sw_fallback;
            }
        }
    }

    /* Check rasterizer / blend state support. (D3DRS_TWOSIDEDSTENCILMODE is lowered
     * natively on GPU into 1 or 2 winding-culled stencil passes so DS never splits.) */
    if (st->rs[D3DDDIRS_FILLMODE] != D3DFILL_SOLID ||
        st->rs[D3DDDIRS_FOGENABLE] != 0u ||
        st->rs[D3DDDIRS_CLIPPLANEENABLE] != 0u) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        goto sw_fallback;
    }

    BOOLEAN two_sided = (active_stencil && st->rs[D3DDDIRS_TWOSIDEDSTENCILMODE] != 0u)
                            ? TRUE
                            : FALSE;
    UINT cull = st->rs[D3DDDIRS_CULLMODE];
    BOOLEAN two_sided_split = (two_sided && cull == D3DCULL_NONE) ? TRUE : FALSE;
    UINT32 draw_passes = two_sided_split ? 2u : 1u;

    UINT8 b_src = G7_3D_BLEND_ONE, b_dst = G7_3D_BLEND_ZERO, b_op = G7_3D_BLENDOP_ADD;
    UINT8 b_src_a = G7_3D_BLEND_ONE, b_dst_a = G7_3D_BLEND_ZERO, b_op_a = G7_3D_BLENDOP_ADD;
    if (use_blend) {
        b_src = umd_r3d_map_blend(st->rs[D3DDDIRS_SRCBLEND]);
        b_dst = umd_r3d_map_blend(st->rs[D3DDDIRS_DESTBLEND]);
        b_op = umd_r3d_map_blend_op(st->rs[D3DDDIRS_BLENDOP]);
        if (b_src == 0xFFu || b_dst == 0xFFu || b_op == 0xFFu) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        if (st->rs[D3DDDIRS_SEPARATEALPHABLENDENABLE]) {
            b_src_a = umd_r3d_map_blend(st->rs[D3DDDIRS_SRCBLENDALPHA]);
            b_dst_a = umd_r3d_map_blend(st->rs[D3DDDIRS_DESTBLENDALPHA]);
            b_op_a = umd_r3d_map_blend_op(st->rs[D3DDDIRS_BLENDOPALPHA]);
            if (b_src_a == 0xFFu || b_dst_a == 0xFFu || b_op_a == 0xFFu) {
                if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
                goto sw_fallback;
            }
        } else {
            b_src_a = b_src;
            b_dst_a = b_dst;
            b_op_a = b_op;
        }
    }

    /* Validate stream 0 & vertex declaration mask. */
    const G7_STREAM_STATE *ss0 = &st->streams[0];
    if (ss0->stride < 4u || ss0->stride > G7_3D_MAX_VERTEX_STRIDE || (ss0->stride & 3u) != 0u) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        goto sw_fallback;
    }
    G7_R3D_VDECL_PLAN vplan;
    if (!umd_r3d_build_vdecl_mask(st, vl, ss0->stride, &vplan)) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        goto sw_fallback;
    }
    UINT32 vdecl_mask = vplan.mask;
    UINT32 out_vstride = vplan.canon_stride;

    /* Validate vertex and index source ranges. */
    const UINT8 *vb_src = NULL;
    UINT32 vb_bytes = 0u;
    UINT32 vb_num_verts = 0u;
    UINT32 draw_start_index = 0u;
    INT32  draw_base_vertex = 0;

    if (indexed) {
        if (!idx_ptr || (idx_stride != 2u && idx_stride != 4u)) {
            *out_hr = E_INVALIDARG;
            return TRUE;
        }
        UINT64 need_ib = (UINT64)start_idx_bytes + (UINT64)elem_count * (UINT64)idx_stride;
        if (idx_byte_limit != 0u && need_ib > (UINT64)idx_byte_limit) {
            *out_hr = E_INVALIDARG;
            return TRUE;
        }
    }

    if (ss0->is_um) {
        if (!ss0->um_ptr || base_stream0_bytes < 0)
            return FALSE;
        if (indexed) {
            /* Scan referenced indices to determine exact tight UP vertex count. */
            INT64 max_vi = -1;
            const UINT8 *ip_base = (const UINT8 *)idx_ptr + (SIZE_T)start_idx_bytes;
            for (UINT32 i = 0u; i < elem_count; ++i) {
                INT64 vi;
                if (idx_stride == 2u) {
                    UINT16 v16 = 0u;
                    umd_copy(&v16, ip_base + (SIZE_T)i * 2u, 2u);
                    vi = base_vertex + (INT64)v16;
                } else {
                    UINT32 v32 = 0u;
                    umd_copy(&v32, ip_base + (SIZE_T)i * 4u, 4u);
                    vi = base_vertex + (INT64)v32;
                }
                if (vi < 0 || vi >= (INT64)G7_3D_MAX_VERTICES_PER_DRAW)
                    return FALSE;
                if (vi > max_vi)
                    max_vi = vi;
            }
            if (max_vi < 0)
                return FALSE;
            vb_num_verts = (UINT32)(max_vi + 1);
            vb_src = (const UINT8 *)ss0->um_ptr + (SIZE_T)base_stream0_bytes;
            vb_bytes = vb_num_verts * ss0->stride;
            draw_start_index = 0u;
            draw_base_vertex = (INT32)base_vertex;
        } else {
            if (non_indexed_start_vert < 0)
                return FALSE;
            vb_num_verts = elem_count;
            vb_src = (const UINT8 *)ss0->um_ptr + (SIZE_T)base_stream0_bytes +
                     (SIZE_T)non_indexed_start_vert * (SIZE_T)ss0->stride;
            vb_bytes = vb_num_verts * ss0->stride;
            draw_start_index = 0u;
            draw_base_vertex = 0;
        }
    } else {
        if (!ss0->vb || !ss0->vb->subs[0].sys_ptr || base_stream0_bytes < 0)
            return FALSE;
        UINT64 start_off = (UINT64)ss0->offset + (UINT64)base_stream0_bytes;
        if (start_off >= (UINT64)ss0->vb->subs[0].byte_size)
            return FALSE;
        UINT32 avail = ss0->vb->subs[0].byte_size - (UINT32)start_off;
        UINT32 total_v = avail / ss0->stride;
        if (total_v == 0u || total_v > G7_3D_MAX_VERTICES_PER_DRAW)
            return FALSE;
        vb_src = (const UINT8 *)ss0->vb->subs[0].sys_ptr + (SIZE_T)start_off;
        vb_bytes = total_v * ss0->stride;
        vb_num_verts = total_v;
        if (indexed) {
            draw_start_index = start_idx_bytes / idx_stride;
            draw_base_vertex = (INT32)base_vertex;
        } else {
            if (non_indexed_start_vert < 0 ||
                (UINT64)non_indexed_start_vert + (UINT64)elem_count > (UINT64)total_v)
                return FALSE;
            draw_start_index = (UINT32)non_indexed_start_vert;
            draw_base_vertex = 0;
        }
    }

    /* Inspect bound textures across all 8 samplers. */
    UINT32 active_tex_mask = 0u;
    if (st->ps) {
        if (st->ps->is_sm3) {
            for (UINT s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
                if (st->textures[s] != NULL)
                    active_tex_mask |= (1u << s);
            }
        } else {
            active_tex_mask = st->ps->program.info.ps_sampled_mask;
        }
    } else {
        for (UINT s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
            if (st->tss[s][D3DDDITSS_COLOROP] == D3DTOP_DISABLE)
                break;
            if (st->textures[s] != NULL)
                active_tex_mask |= (1u << s);
        }
    }

    UINT32 tex_count = 0u;
    UINT32 tex_stage_need = 0u;
    for (UINT s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
        if ((active_tex_mask & (1u << s)) == 0u)
            continue;
        G7_RESOURCE *tex = st->textures[s];
        if (!tex)
            continue;
        tex_count++;
        if (s > 0u && (dev->r3d.caps & G7_3D_CAP_TEXTURES_8) == 0u) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        if (tex->is_volume || tex->is_depth_stencil || tex->is_linear_buffer) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        if (tex->is_cubemap && (dev->r3d.caps & G7_3D_CAP_CUBEMAP) == 0u) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        UINT32 tfmt = umd_r3d_map_tex_fmt(tex->format);
        if (tfmt == 0u) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        if (g7_3d_tex_fmt_is_bc(tfmt) && (dev->r3d.caps & G7_3D_CAP_DXT_BC123) == 0u) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        if (tex->subs[0].width > G7_3D_MAX_WIDTH || tex->subs[0].height > G7_3D_MAX_HEIGHT) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
        BOOLEAN dup = FALSE;
        for (UINT prev = 0u; prev < s; ++prev) {
            if ((active_tex_mask & (1u << prev)) != 0u && st->textures[prev] == tex) {
                dup = TRUE;
                break;
            }
        }
        if (!dup && umd_r3d_tex_needs_upload(tex)) {
            UINT64 tb = 0ull;
            UINT32 tk = tex->is_cubemap ? G7_3D_TEX_KIND_CUBE : G7_3D_TEX_KIND_2D;
            UINT32 mips = tex->mip_levels ? tex->mip_levels : 1u;
            if (!g7_3d_tex_mip_bytes(tk, tfmt, tex->subs[0].width, tex->subs[0].height,
                                     tex->is_cubemap ? 6u : 1u, mips, &tb) ||
                tb > (UINT64)dev->r3d.stage_max) {
                if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
                goto sw_fallback;
            }
            tex_stage_need += ((UINT32)tb + 15u) & ~15u;
        }
    }
    if (tex_count > 1u && (dev->r3d.caps & G7_3D_CAP_TEXTURES_8) == 0u) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        goto sw_fallback;
    }

    /* Compute staging bytes required by this draw atomically before emitting any op. */
    UINT32 out_vb_bytes = vplan.needs_repack ? (vb_num_verts * out_vstride) : vb_bytes;
    BOOLEAN need_vb_upload = (vplan.needs_repack || ss0->is_um || ss0->vb->r3d_res_id == 0u ||
                              ss0->vb->r3d_gpu_ver != ss0->vb->r3d_cpu_ver ||
                              ss0->offset != 0u || base_stream0_bytes != 0)
                                 ? TRUE
                                 : FALSE;
    BOOLEAN need_ib_upload = FALSE;
    UINT32 ib_upload_bytes = 0u;
    const UINT8 *ib_src = NULL;
    if (indexed) {
        if (st->indices.is_um || !st->indices.ib) {
            need_ib_upload = TRUE;
            ib_upload_bytes = elem_count * idx_stride;
            ib_src = (const UINT8 *)idx_ptr + (SIZE_T)start_idx_bytes;
            draw_start_index = 0u;
        } else {
            if (st->indices.ib->r3d_res_id == 0u ||
                st->indices.ib->r3d_gpu_ver != st->indices.ib->r3d_cpu_ver) {
                need_ib_upload = TRUE;
                ib_upload_bytes = st->indices.ib->subs[0].byte_size;
                ib_src = (const UINT8 *)st->indices.ib->subs[0].sys_ptr;
            }
        }
    }

    UINT32 vs_bc_bytes = (st->vs && st->vs->raw_code) ? (st->vs->raw_words * 4u) : 0u;
    UINT32 ps_bc_bytes = (st->ps && st->ps->raw_code) ? (st->ps->raw_words * 4u) : 0u;
    UINT32 vs_const_cnt = st->vs ? (st->vs->is_sm3 ? G7_MAX_VS_CONSTS :
                                    (st->vs->program.info.max_const_reg < G7_MAX_VS_CONSTS
                                         ? (st->vs->program.info.max_const_reg + 1u)
                                         : G7_MAX_VS_CONSTS))
                                 : 4u; /* FFP WVP 4x4 matrix */
    UINT32 ps_const_cnt = st->ps ? (st->ps->is_sm3 ? G7_MAX_PS_CONSTS :
                                    (st->ps->program.info.max_const_reg < 32u
                                         ? (st->ps->program.info.max_const_reg + 1u)
                                         : 32u))
                                 : 1u; /* FFP TFACTOR */

    UINT32 total_stage_need = tex_stage_need +
                              (need_vb_upload ? ((out_vb_bytes + 15u) & ~15u) : 0u) +
                              (need_ib_upload ? ((ib_upload_bytes + 15u) & ~15u) : 0u) +
                              ((vs_bc_bytes + 15u) & ~15u) +
                              ((ps_bc_bytes + 15u) & ~15u) +
                              ((vs_const_cnt * 16u + 15u) & ~15u) +
                              ((ps_const_cnt * 16u + 15u) & ~15u);

    if (total_stage_need > dev->r3d.stage_max ||
        !umd_r3d_ensure_staging_cap(dev, total_stage_need)) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }

    if (!umd_r3d_ensure_upload_allocs(dev)) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        goto sw_fallback;
    }

    /* Flush previous batch BEFORE staging dirty textures (umd_map_subres may flush) or
     * whenever staging, ops, relocs, allocs, or 64-draw pass limit would overflow. */
    BOOLEAN any_tex_dirty = (tex_stage_need > 0u) ? TRUE : FALSE;
    UINT32 worst_ops = two_sided_split ? 18u : 16u;
    UINT32 worst_op_bytes = (UINT32)(sizeof(G7_3D_CMD_BIND_RT) +
                                     2u * sizeof(G7_3D_CMD_UPLOAD_BUF) +
                                     8u * sizeof(G7_3D_CMD_UPLOAD_TEX) +
                                     sizeof(G7_3D_CMD_SET_SHADER) +
                                     draw_passes * (sizeof(G7_3D_CMD_SET_STATE) +
                                                    sizeof(G7_3D_CMD_DRAW)));
    if ((any_tex_dirty && dev->r3d.op_count > 0u) ||
        dev->r3d.staging_used + total_stage_need > dev->r3d.stage_cap ||
        dev->r3d.op_count + worst_ops > G7_3D_MAX_OPS_PER_BATCH ||
        dev->r3d.op_bytes + worst_op_bytes > G7_RENDER_3D_MAX_OP_BYTES ||
        dev->r3d.reloc_count + 16u > G7_RENDER_3D_MAX_RELOCS ||
        dev->r3d.alloc_count + 4u > G7_RENDER_3D_MAX_ALLOCS ||
        dev->r3d.draw_count + draw_passes > G7_3D_MAX_DRAWS_PER_PASS) {
        if (FAILED(umd_r3d_flush_batch(dev))) {
            if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
            goto sw_fallback;
        }
    }

    /* Pre-stage dirty textures atomically BEFORE emitting any op for this draw. */
    UINT32 tex_soff[G7_3D_MAX_SAMPLERS];
    UINT32 tex_tbytes[G7_3D_MAX_SAMPLERS];
    BOOLEAN tex_upload[G7_3D_MAX_SAMPLERS];
    umd_zero(tex_soff, sizeof(tex_soff));
    umd_zero(tex_tbytes, sizeof(tex_tbytes));
    umd_zero(tex_upload, sizeof(tex_upload));

    for (UINT s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
        if ((active_tex_mask & (1u << s)) == 0u)
            continue;
        G7_RESOURCE *tex = st->textures[s];
        if (!tex)
            continue;
        /* Avoid re-uploading the same G7_RESOURCE bound on multiple stages in one draw. */
        BOOLEAN dup = FALSE;
        for (UINT prev = 0u; prev < s; ++prev) {
            if ((active_tex_mask & (1u << prev)) != 0u && st->textures[prev] == tex) {
                dup = TRUE;
                break;
            }
        }
        if (dup)
            continue;
        BOOLEAN need_upload = umd_r3d_tex_needs_upload(tex);
        if (tex->r3d_res_id == 0u)
            tex->r3d_res_id = umd_r3d_alloc_res_id(dev);
        if (need_upload) {
            UINT32 tk = tex->is_cubemap ? G7_3D_TEX_KIND_CUBE : G7_3D_TEX_KIND_2D;
            UINT32 tfmt = umd_r3d_map_tex_fmt(tex->format);
            if (!umd_r3d_pack_tex_to_staging(dev, tex, tk, tfmt, &tex_soff[s], &tex_tbytes[s])) {
                if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
                return FALSE;
            }
            tex_upload[s] = TRUE;
        }
    }

    D3DKMT_HANDLE h_up = dev->r3d.upload_alloc[dev->r3d.upload_idx];

    /* 1. BIND_RT */
    if (!umd_r3d_emit_bind_rt(dev, dev->rt0, dev->rt0_sub, ds, dev->ds_sub, TRUE)) {
        if (has_sm3) { *out_hr = D3DDDIERR_NOTAVAILABLE; return TRUE; }
        return FALSE;
    }

    /* 2. UPLOAD_BUF (VB & optional IB) */
    UINT32 vb_id;
    if (vplan.needs_repack || ss0->is_um || ss0->offset != 0u || base_stream0_bytes != 0) {
        vb_id = G7_R3D_TRANSIENT_VB_ID;
    } else {
        if (ss0->vb->r3d_res_id == 0u)
            ss0->vb->r3d_res_id = umd_r3d_alloc_res_id(dev);
        vb_id = ss0->vb->r3d_res_id;
    }
    if (need_vb_upload) {
        UINT32 soff = 0u;
        if (vplan.needs_repack) {
            if (!umd_r3d_stage_repack_vb(dev, &vplan, vb_src, ss0->stride, vb_num_verts, &soff))
                return FALSE;
        } else {
            if (!umd_r3d_stage_append(dev, vb_src, vb_bytes, &soff))
                return FALSE;
        }
        G7_3D_CMD_UPLOAD_BUF ucmd;
        umd_zero(&ucmd, sizeof(ucmd));
        ucmd.hdr.opcode = G7_3D_OP_UPLOAD_BUF;
        ucmd.hdr.size_bytes = (UINT16)sizeof(ucmd);
        ucmd.hdr.flags = G7_3D_BUF_FLAG_CPU_DIRTY |
                         ((ss0->is_um || vplan.needs_repack) ? G7_3D_BUF_FLAG_DYNAMIC : 0u);
        ucmd.buf_id = vb_id;
        ucmd.kind = G7_3D_BUF_KIND_VB;
        ucmd.size_bytes = out_vb_bytes;
        ucmd.stride = out_vstride;
        ucmd.flags = ucmd.hdr.flags;
        UINT32 op_off = 0u;
        if (!umd_r3d_emit_raw_op(dev, &ucmd, sizeof(ucmd), &op_off) ||
            !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_UPLOAD_BUF, gpa),
                               h_up, soff, out_vb_bytes, G7_R3D_RELOC_FLAG_READ))
            return FALSE;
        if (!vplan.needs_repack && !ss0->is_um && ss0->offset == 0u && base_stream0_bytes == 0)
            ss0->vb->r3d_gpu_ver = ss0->vb->r3d_cpu_ver;
    }

    UINT32 ib_id = 0u;
    if (indexed) {
        if (st->indices.is_um || !st->indices.ib) {
            ib_id = G7_R3D_TRANSIENT_IB_ID;
        } else {
            if (st->indices.ib->r3d_res_id == 0u)
                st->indices.ib->r3d_res_id = umd_r3d_alloc_res_id(dev);
            ib_id = st->indices.ib->r3d_res_id;
        }
        if (need_ib_upload) {
            UINT32 soff = 0u;
            if (!umd_r3d_stage_append(dev, ib_src, ib_upload_bytes, &soff))
                return FALSE;
            G7_3D_CMD_UPLOAD_BUF ucmd;
            umd_zero(&ucmd, sizeof(ucmd));
            ucmd.hdr.opcode = G7_3D_OP_UPLOAD_BUF;
            ucmd.hdr.size_bytes = (UINT16)sizeof(ucmd);
            ucmd.hdr.flags = G7_3D_BUF_FLAG_CPU_DIRTY |
                             (st->indices.is_um ? G7_3D_BUF_FLAG_DYNAMIC : 0u);
            ucmd.buf_id = ib_id;
            ucmd.kind = G7_3D_BUF_KIND_IB;
            ucmd.size_bytes = ib_upload_bytes;
            ucmd.stride = idx_stride;
            ucmd.flags = ucmd.hdr.flags;
            UINT32 op_off = 0u;
            if (!umd_r3d_emit_raw_op(dev, &ucmd, sizeof(ucmd), &op_off) ||
                !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_UPLOAD_BUF, gpa),
                                   h_up, soff, ib_upload_bytes, G7_R3D_RELOC_FLAG_READ))
                return FALSE;
            if (!st->indices.is_um && st->indices.ib)
                st->indices.ib->r3d_gpu_ver = st->indices.ib->r3d_cpu_ver;
        }
    }

    /* 3. UPLOAD_TEX for pre-staged dirty textures */
    for (UINT s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
        if (!tex_upload[s])
            continue;
        G7_RESOURCE *tex = st->textures[s];
        UINT32 tk = tex->is_cubemap ? G7_3D_TEX_KIND_CUBE : G7_3D_TEX_KIND_2D;
        UINT32 tfmt = umd_r3d_map_tex_fmt(tex->format);
        UINT32 mips = tex->mip_levels ? tex->mip_levels : 1u;
        G7_3D_CMD_UPLOAD_TEX tcmd;
        umd_zero(&tcmd, sizeof(tcmd));
        tcmd.hdr.opcode = G7_3D_OP_UPLOAD_TEX;
        tcmd.hdr.size_bytes = (UINT16)sizeof(tcmd);
        tcmd.tex_id = tex->r3d_res_id;
        tcmd.kind = tk;
        tcmd.fmt = tfmt;
        tcmd.w = tex->subs[0].width;
        tcmd.h = tex->subs[0].height;
        tcmd.depth_or_faces = tex->is_cubemap ? 6u : 1u;
        tcmd.mip_levels = mips;
        tcmd.flags = (st->tss[s][D3DDDITSS_SRGBTEXTURE] != 0u) ? G7_3D_TEX_FLAG_SRGB : 0u;
        tcmd.total_bytes = tex_tbytes[s];
        UINT32 op_off = 0u;
        if (!umd_r3d_emit_raw_op(dev, &tcmd, sizeof(tcmd), &op_off) ||
            !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_UPLOAD_TEX, gpa),
                               h_up, tex_soff[s], tex_tbytes[s], G7_R3D_RELOC_FLAG_READ))
            return FALSE;
        tex->r3d_gpu_ver = tex->r3d_cpu_ver;
    }

    /* 4. SET_SHADER (raw SM2/3 bytecode + SHA-256 + constants, or FFP SHA-256 + WVP) */
    {
        G7_3D_CMD_SET_SHADER scmd;
        umd_zero(&scmd, sizeof(scmd));
        scmd.hdr.opcode = G7_3D_OP_SET_SHADER;
        scmd.hdr.size_bytes = (UINT16)sizeof(scmd);

        UINT32 vs_bc_off = 0u, ps_bc_off = 0u;
        UINT32 vs_c_off = 0u, ps_c_off = 0u;

        if (st->vs) {
            umd_copy(scmd.vs_sha256, st->vs->sha256, 32u);
            BOOLEAN vs_is_v3 = (st->vs->raw_code &&
                                (((st->vs->raw_code[0] >> 8u) & 0xFFu) >= 3u))
                                   ? TRUE
                                   : FALSE;
            scmd.flags |= vs_is_v3 ? G7_3D_SHADER_FLAG_SM3 : G7_3D_SHADER_FLAG_SM2;
            if (vs_bc_bytes > 0u) {
                if (!umd_r3d_stage_append(dev, st->vs->raw_code, vs_bc_bytes, &vs_bc_off))
                    return FALSE;
                scmd.vs_bc_bytes = vs_bc_bytes;
            }
            if (vs_const_cnt > 0u) {
                if (!umd_r3d_stage_append(dev, st->vs_constants, vs_const_cnt * 16u, &vs_c_off))
                    return FALSE;
                scmd.vs_const_vec4_count = vs_const_cnt;
            }
        } else {
            UINT32 ffp_vs_key[4] = { 0x56463747u, vdecl_mask, vl->is_clip_space ? 1u : 0u, 0u };
            umd_r3d_sha256((const UINT8 *)ffp_vs_key, sizeof(ffp_vs_key), scmd.vs_sha256);
            scmd.flags |= G7_3D_SHADER_FLAG_FFP;
            D3DMATRIX wv, wvp;
            if (vl->is_clip_space) {
                umd_matrix_mul(&st->world, &st->view, &wv);
                umd_matrix_mul(&wv, &st->proj, &wvp);
            } else {
                umd_matrix_identity(&wvp);
            }
            if (!umd_r3d_stage_append(dev, &wvp, 64u, &vs_c_off))
                return FALSE;
            scmd.vs_const_vec4_count = 4u;
        }

        if (st->ps) {
            umd_copy(scmd.ps_sha256, st->ps->sha256, 32u);
            BOOLEAN ps_is_v3 = (st->ps->raw_code &&
                                (((st->ps->raw_code[0] >> 8u) & 0xFFu) >= 3u))
                                   ? TRUE
                                   : FALSE;
            scmd.flags |= ps_is_v3 ? G7_3D_SHADER_FLAG_SM3 : G7_3D_SHADER_FLAG_SM2;
            if (ps_bc_bytes > 0u) {
                if (!umd_r3d_stage_append(dev, st->ps->raw_code, ps_bc_bytes, &ps_bc_off))
                    return FALSE;
                scmd.ps_bc_bytes = ps_bc_bytes;
            }
            if (ps_const_cnt > 0u) {
                if (!umd_r3d_stage_append(dev, st->ps_constants, ps_const_cnt * 16u, &ps_c_off))
                    return FALSE;
                scmd.ps_const_vec4_count = ps_const_cnt;
            }
        } else {
            UINT32 ffp_ps_key[8] = {
                0x50463747u,
                active_tex_mask,
                st->tss[0][D3DDDITSS_COLOROP],
                st->tss[0][D3DDDITSS_COLORARG1],
                st->tss[0][D3DDDITSS_COLORARG2],
                st->tss[0][D3DDDITSS_ALPHAOP],
                st->tss[0][D3DDDITSS_ALPHAARG1],
                st->tss[0][D3DDDITSS_ALPHAARG2]
            };
            umd_r3d_sha256((const UINT8 *)ffp_ps_key, sizeof(ffp_ps_key), scmd.ps_sha256);
            scmd.flags |= G7_3D_SHADER_FLAG_FFP;
            UINT32 tf = st->rs[D3DDDIRS_TEXTUREFACTOR];
            FLOAT tf_vec[4] = {
                (FLOAT)((tf >> 16u) & 0xFFu) * (1.0f / 255.0f),
                (FLOAT)((tf >>  8u) & 0xFFu) * (1.0f / 255.0f),
                (FLOAT)( tf         & 0xFFu) * (1.0f / 255.0f),
                (FLOAT)((tf >> 24u) & 0xFFu) * (1.0f / 255.0f)
            };
            if (!umd_r3d_stage_append(dev, tf_vec, 16u, &ps_c_off))
                return FALSE;
            scmd.ps_const_vec4_count = 1u;
        }

        UINT32 op_off = 0u;
        if (!umd_r3d_emit_raw_op(dev, &scmd, sizeof(scmd), &op_off))
            return FALSE;
        if (scmd.vs_bc_bytes > 0u &&
            !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_SET_SHADER, vs_bc_gpa),
                               h_up, vs_bc_off, scmd.vs_bc_bytes, G7_R3D_RELOC_FLAG_READ))
            return FALSE;
        if (scmd.ps_bc_bytes > 0u &&
            !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_SET_SHADER, ps_bc_gpa),
                               h_up, ps_bc_off, scmd.ps_bc_bytes, G7_R3D_RELOC_FLAG_READ))
            return FALSE;
        if (scmd.vs_const_vec4_count > 0u &&
            !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_SET_SHADER, vs_const_gpa),
                               h_up, vs_c_off, scmd.vs_const_vec4_count * 16u, G7_R3D_RELOC_FLAG_READ))
            return FALSE;
        if (scmd.ps_const_vec4_count > 0u &&
            !umd_r3d_add_reloc(dev, op_off + (UINT32)offsetof(G7_3D_CMD_SET_SHADER, ps_const_gpa),
                               h_up, ps_c_off, scmd.ps_const_vec4_count * 16u, G7_R3D_RELOC_FLAG_READ))
            return FALSE;
    }

    /* 5 & 6. SET_STATE + DRAW (with native 1- or 2-pass two-sided stencil lowering) */
    {
        G7_3D_CMD_SET_STATE stc;
        umd_zero(&stc, sizeof(stc));
        stc.hdr.opcode = G7_3D_OP_SET_STATE;
        stc.hdr.size_bytes = (UINT16)sizeof(stc);

        UINT32 vpx = st->has_viewport ? st->viewport.X : 0u;
        UINT32 vpy = st->has_viewport ? st->viewport.Y : 0u;
        UINT32 vpw = st->has_viewport ? st->viewport.Width : rt_sub->width;
        UINT32 vph = st->has_viewport ? st->viewport.Height : rt_sub->height;
        if (vpx >= G7_3D_MAX_WIDTH || vpy >= G7_3D_MAX_HEIGHT || vpw == 0u || vph == 0u) {
            *out_hr = S_OK;
            return TRUE;
        }
        if (vpw > G7_3D_MAX_WIDTH - vpx)  vpw = G7_3D_MAX_WIDTH - vpx;
        if (vph > G7_3D_MAX_HEIGHT - vpy) vph = G7_3D_MAX_HEIGHT - vpy;

        FLOAT minz = umd_clamp01(st->min_z);
        FLOAT maxz = umd_clamp01(st->max_z);
        if (maxz < minz) maxz = minz;

        stc.vp_x_bits = umd_r3d_f32_bits((FLOAT)vpx);
        stc.vp_y_bits = umd_r3d_f32_bits((FLOAT)vpy);
        stc.vp_w_bits = umd_r3d_f32_bits((FLOAT)vpw);
        stc.vp_h_bits = umd_r3d_f32_bits((FLOAT)vph);
        stc.vp_minz_bits = umd_r3d_f32_bits(minz);
        stc.vp_maxz_bits = umd_r3d_f32_bits(maxz);

        if (st->rs[D3DDDIRS_SCISSORTESTENABLE] && st->has_scissor) {
            RECT sc;
            if (!umd_clip_rect(st->scissor, 0, 0, (LONG)rt_sub->width, (LONG)rt_sub->height, &sc)) {
                *out_hr = S_OK;
                return TRUE;
            }
            stc.scissor_enable = 1u;
            stc.scissor_x = (UINT32)sc.left;
            stc.scissor_y = (UINT32)sc.top;
            stc.scissor_w = (UINT32)(sc.right - sc.left);
            stc.scissor_h = (UINT32)(sc.bottom - sc.top);
        }

        stc.depth_enable = (use_z && ds != NULL) ? 1u : 0u;
        stc.depth_write = (stc.depth_enable && st->rs[D3DDDIRS_ZWRITEENABLE]) ? 1u : 0u;
        stc.depth_func = umd_r3d_map_cmp(st->rs[D3DDDIRS_ZFUNC]);

        stc.stencil_enable = active_stencil ? 1u : 0u;
        stc.stencil_func = umd_r3d_map_cmp(st->rs[D3DDDIRS_STENCILFUNC]);
        stc.stencil_fail_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_STENCILFAIL]);
        stc.stencil_zfail_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_STENCILZFAIL]);
        stc.stencil_pass_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_STENCILPASS]);
        stc.stencil_ref = (UINT8)(st->rs[D3DDDIRS_STENCILREF] & 0xFFu);
        stc.stencil_read_mask = (UINT8)(st->rs[D3DDDIRS_STENCILMASK] & 0xFFu);
        stc.stencil_write_mask = (UINT8)(st->rs[D3DDDIRS_STENCILWRITEMASK] & 0xFFu);

        stc.blend_enable = use_blend ? 1u : 0u;
        stc.blend_src = b_src;
        stc.blend_dst = b_dst;
        stc.blend_op = b_op;
        stc.blend_src_alpha = b_src_a;
        stc.blend_dst_alpha = b_dst_a;
        stc.blend_op_alpha = b_op_a;
        stc.color_write_mask = (UINT8)(st->rs[D3DDDIRS_COLORWRITEENABLE] & 0x0Fu);

        stc.front_face_ccw = 0u; /* D3D9 default front face is CW */
        if (cull == D3DCULL_NONE)      stc.cull_mode = G7_3D_CULL_NONE;
        else if (cull == D3DCULL_CW)   stc.cull_mode = G7_3D_CULL_FRONT;
        else                           stc.cull_mode = G7_3D_CULL_BACK;

        stc.alpha_test_enable = st->rs[D3DDDIRS_ALPHATESTENABLE] ? 1u : 0u;
        stc.alpha_test_func = umd_r3d_map_cmp(st->rs[D3DDDIRS_ALPHAFUNC]);
        stc.alpha_test_ref = st->rs[D3DDDIRS_ALPHAREF] & 0xFFu;
        stc.blend_factor_argb = st->rs[D3DDDIRS_BLENDFACTOR];

        for (UINT s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
            G7_3D_SAMPLER_STATE *smp = &stc.samplers[s];
            if ((active_tex_mask & (1u << s)) == 0u || !st->textures[s]) {
                smp->tex_id = 0u;
                continue;
            }
            smp->tex_id = st->textures[s]->r3d_res_id;
            smp->addr_u = umd_r3d_map_addr(st->tss[s][D3DDDITSS_ADDRESSU]);
            smp->addr_v = umd_r3d_map_addr(st->tss[s][D3DDDITSS_ADDRESSV]);
            smp->addr_w = umd_r3d_map_addr(st->tss[s][D3DDDITSS_ADDRESSW]);
            UINT minf = st->tss[s][D3DDDITSS_MINFILTER];
            UINT magf = st->tss[s][D3DDDITSS_MAGFILTER];
            UINT mipf = st->tss[s][D3DDDITSS_MIPFILTER];
            smp->min_filter = (minf == D3DDDITEXF_LINEAR || minf == D3DDDITEXF_ANISOTROPIC)
                                  ? G7_3D_FILTER_LINEAR
                                  : G7_3D_FILTER_POINT;
            smp->mag_filter = (magf == D3DDDITEXF_LINEAR || magf == D3DDDITEXF_ANISOTROPIC)
                                  ? G7_3D_FILTER_LINEAR
                                  : G7_3D_FILTER_POINT;
            smp->mip_filter = (mipf == D3DDDITEXF_LINEAR)
                                  ? G7_3D_MIP_LINEAR
                                  : ((mipf == D3DDDITEXF_POINT) ? G7_3D_MIP_POINT : G7_3D_MIP_NONE);
            UINT aniso = st->tss[s][D3DDDITSS_MAXANISOTROPY];
            smp->max_aniso = (minf == D3DDDITEXF_ANISOTROPIC && aniso >= 2u) ? 2u : 1u;
            smp->srgb = st->tss[s][D3DDDITSS_SRGBTEXTURE] ? 1u : 0u;
            smp->border_argb = st->tss[s][D3DDDITSS_BORDERCOLOR];
        }

        G7_3D_CMD_DRAW dcmd;
        umd_zero(&dcmd, sizeof(dcmd));
        dcmd.hdr.opcode = G7_3D_OP_DRAW;
        dcmd.hdr.size_bytes = (UINT16)sizeof(dcmd);
        dcmd.prim_type = r3d_prim;
        dcmd.indexed = indexed ? 1u : 0u;
        dcmd.vb_id = vb_id;
        dcmd.ib_id = indexed ? ib_id : 0u;
        dcmd.ib_fmt_u32 = (indexed && idx_stride == 4u) ? 1u : 0u;
        dcmd.vertex_stride = out_vstride;
        dcmd.vertex_decl_mask = vdecl_mask;
        dcmd.base_vertex = draw_base_vertex;
        dcmd.start_index = draw_start_index;
        dcmd.prim_count = prim_count;
        dcmd.num_vertices = vb_num_verts;

        if (two_sided && cull == D3DCULL_CW) {
            /* CULL_CW renders only CCW (back) faces: apply CCW stencil ops directly. */
            stc.stencil_func = umd_r3d_map_cmp(st->rs[D3DDDIRS_CCW_STENCILFUNC]);
            stc.stencil_fail_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_CCW_STENCILFAIL]);
            stc.stencil_zfail_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_CCW_STENCILZFAIL]);
            stc.stencil_pass_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_CCW_STENCILPASS]);
            if (!umd_r3d_emit_raw_op(dev, &stc, sizeof(stc), NULL) ||
                !umd_r3d_emit_raw_op(dev, &dcmd, sizeof(dcmd), NULL))
                return FALSE;
            dev->r3d.draw_count++;
        } else if (two_sided_split) {
            /* Pass 1: CW (front) faces with front stencil state (cull CCW back faces). */
            stc.cull_mode = G7_3D_CULL_BACK;
            if (!umd_r3d_emit_raw_op(dev, &stc, sizeof(stc), NULL) ||
                !umd_r3d_emit_raw_op(dev, &dcmd, sizeof(dcmd), NULL))
                return FALSE;
            dev->r3d.draw_count++;

            /* Pass 2: CCW (back) faces with CCW stencil state (cull CW front faces). */
            stc.cull_mode = G7_3D_CULL_FRONT;
            stc.stencil_func = umd_r3d_map_cmp(st->rs[D3DDDIRS_CCW_STENCILFUNC]);
            stc.stencil_fail_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_CCW_STENCILFAIL]);
            stc.stencil_zfail_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_CCW_STENCILZFAIL]);
            stc.stencil_pass_op = umd_r3d_map_stencil_op(st->rs[D3DDDIRS_CCW_STENCILPASS]);
            if (!umd_r3d_emit_raw_op(dev, &stc, sizeof(stc), NULL) ||
                !umd_r3d_emit_raw_op(dev, &dcmd, sizeof(dcmd), NULL))
                return FALSE;
            dev->r3d.draw_count++;
        } else {
            if (!umd_r3d_emit_raw_op(dev, &stc, sizeof(stc), NULL) ||
                !umd_r3d_emit_raw_op(dev, &dcmd, sizeof(dcmd), NULL))
                return FALSE;
            dev->r3d.draw_count++;
        }
    }

    if (ds_mutates && ds_sub) {
        ds_sub->r3d_gpu_dirty = TRUE;
        ds_sub->r3d_cpu_dirty = FALSE;
    }
    rt_sub->r3d_gpu_dirty = TRUE;
    dev->r3d.last_dst = rt_sub->hAllocation;
    *out_hr = S_OK;
    return TRUE;

sw_fallback:
    if (ds_mutates && ds_sub) {
        ds_sub->r3d_cpu_dirty = TRUE;
        ds_sub->r3d_gpu_dirty = FALSE;
    }
    return FALSE;
}

#endif /* G7_UMD_RENDER3D_DRAW */
