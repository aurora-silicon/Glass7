/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 SP1 x64 Direct3D 9Ex General 3D GPU Verification & FPS Benchmark.
 *
 * Freestanding Win64 C11 PE32+ console executable:
 *   - ZERO CRT / UCRT / libm dependencies (-ffreestanding -fno-builtin -nostdlib)
 *   - Static imports strictly limited to Win7 inbox KERNEL32.dll, USER32.dll, GDI32.dll
 *   - Dynamically loads d3d9.dll (Direct3DCreate9Ex)
 *   - Renders a 4-pass 640x480 3D scene verifying:
 *       Pass 1: Indexed lit 3D rotating cube + hardware D24S8 Z-buffer occlusion check
 *       Pass 2: Semi-transparent alpha-blended plane (SRCALPHA/INVSRCALPHA) in front of cube
 *       Pass 3: DXT1 (BC1) + BGRA8 multi-textured quad + 6-face cubemap-sampled quad
 *       Pass 4: Custom vs_2_0/ps_2_0 (and vs_3_0/ps_3_0 when SM3 exposed) changing constants
 *   - Verifies deterministic per-pass pixel checksums & invariants, times FPS / ktri/s
 *     with genuine D3DQUERYTYPE_EVENT GPU fence synchronization, and emits <500 B
 *     COM1-safe ASCII G73DBENCH lines.
 */
#ifndef WINVER
#define WINVER 0x0601
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define COBJMACROS

#include <windows.h>
#include <d3d9.h>

#include <stddef.h>
#include <stdint.h>

#define BENCH_W              640u
#define BENCH_H              480u
#define BENCH_DEFAULT_FRAMES 60u
#define BENCH_WARMUP_FRAMES  2u
#define BENCH_DEFAULT_MS     20000u
#define BENCH_MAX_OUT_BYTES  490u

#define BENCH_EXIT_PASS      0u
#define BENCH_EXIT_FAIL      1u
#define BENCH_EXIT_IO        2u
#define BENCH_EXIT_CRASH     5u
#define BENCH_EXIT_TIMEOUT   6u

typedef HRESULT (WINAPI *PFN_Direct3DCreate9Ex)(UINT, IDirect3D9Ex **);

/* ---- Vertex Structures ---- */

typedef struct {
    float x, y, z, w;
    float nx, ny, nz, nw;
    float r, g, b, a;
} BENCH_CUBE_VERT;

typedef struct {
    float x, y, z, w;
    float u, v, s, t;
} BENCH_TEX_VERT;

typedef struct {
    float x, y, z, w;
    float r, g, b, a;
} BENCH_COL_VERT;

_Static_assert(sizeof(BENCH_CUBE_VERT) == 48u, "BENCH_CUBE_VERT size");
_Static_assert(sizeof(BENCH_TEX_VERT) == 32u, "BENCH_TEX_VERT size");
_Static_assert(sizeof(BENCH_COL_VERT) == 32u, "BENCH_COL_VERT size");

static const D3DVERTEXELEMENT9 g_decl_cube[4] = {
    { 0,  0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL,   0 },
    { 0, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
    D3DDECL_END()
};

static const D3DVERTEXELEMENT9 g_decl_tex[3] = {
    { 0,  0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
    D3DDECL_END()
};

static const D3DVERTEXELEMENT9 g_decl_col[3] = {
    { 0,  0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
    D3DDECL_END()
};

/* ---- Hand-Assembled Verified D3D9 Shader Bytecodes ---- */

/* vs_2_0: MVP transform (c0..c3) + directional diffuse light (c4=light_obj, c5={0,amb,diff,1}) */
static const uint32_t g_vs20_cube[] = {
    0xFFFE0200u, /* vs_2_0 */
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
    0x0200001Fu, 0x80000003u, 0x900F0001u, /* dcl_normal   v1 */
    0x0200001Fu, 0x8000000Au, 0x900F0002u, /* dcl_color    v2 */
    0x03000009u, 0xC0010000u, 0x90E40000u, 0xA0E40000u, /* dp4 oPos.x, v0, c0 */
    0x03000009u, 0xC0020000u, 0x90E40000u, 0xA0E40001u, /* dp4 oPos.y, v0, c1 */
    0x03000009u, 0xC0040000u, 0x90E40000u, 0xA0E40002u, /* dp4 oPos.z, v0, c2 */
    0x03000009u, 0xC0080000u, 0x90E40000u, 0xA0E40003u, /* dp4 oPos.w, v0, c3 */
    0x03000008u, 0x80010000u, 0x90E40001u, 0xA0E40004u, /* dp3 r0.x, v1, c4 */
    0x0300000Bu, 0x80010000u, 0x80000000u, 0xA0000005u, /* max r0.x, r0.x, c5.x */
    0x04000004u, 0x80010000u, 0x80000000u, 0xA0AA0005u, 0xA0550005u, /* mad r0.x, r0.x, c5.z, c5.y */
    0x03000005u, 0x80070001u, 0x90E40002u, 0x80000000u, /* mul r1.xyz, v2, r0.xxxx */
    0x02000001u, 0x80080001u, 0x90FF0002u,              /* mov r1.w, v2.wwww */
    0x02000001u, 0xD00F0000u, 0x80E40001u,              /* mov oD0, r1 */
    0x0000FFFFu  /* end */
};

/* vs_2_0: clip-space transform oPos = v0 * c0 + c1; oD0 = v1
 * (split into mul + add: D3D9 vs_2_0 forbids reading two distinct c# regs per instruction) */
static const uint32_t g_vs20_col[] = {
    0xFFFE0200u, /* vs_2_0 */
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
    0x0200001Fu, 0x8000000Au, 0x900F0001u, /* dcl_color    v1 */
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u, /* mul r0, v0, c0 */
    0x03000002u, 0xC00F0000u, 0x80E40000u, 0xA0E40001u, /* add oPos, r0, c1 */
    0x02000001u, 0xD00F0000u, 0x90E40001u, /* mov oD0, v1 */
    0x0000FFFFu  /* end */
};

/* ps_2_0: r0 = v0 * c0 + c1; oC0 = r0 */
static const uint32_t g_ps20_tint[] = {
    0xFFFF0200u, /* ps_2_0 */
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl v0 */
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u, /* mul r0, v0, c0 */
    0x03000002u, 0x800F0000u, 0x80E40000u, 0xA0E40001u, /* add r0, r0, c1 */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu  /* end */
};

/* vs_2_0: pass-through clip position + texcoord0 */
static const uint32_t g_vs20_tex[] = {
    0xFFFE0200u, /* vs_2_0 */
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
    0x0200001Fu, 0x80000005u, 0x900F0001u, /* dcl_texcoord v1 */
    0x02000001u, 0xC00F0000u, 0x90E40000u, /* mov oPos, v0 */
    0x02000001u, 0xE00F0000u, 0x90E40001u, /* mov oT0, v1 */
    0x0000FFFFu  /* end */
};

/* ps_2_0: sample s0 (DXT1) and s1 (BGRA8), lrp by c0 */
static const uint32_t g_ps20_multitex[] = {
    0xFFFF0200u, /* ps_2_0 */
    0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
    0x0200001Fu, 0x90000000u, 0xA00F0801u, /* dcl_2d s1 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x03000042u, 0x800F0001u, 0xB0E40000u, 0xA0E40801u, /* texld r1, t0, s1 */
    0x04000012u, 0x800F0002u, 0xA0E40000u, 0x80E40000u, 0x80E40001u, /* lrp r2, c0, r0, r1 */
    0x02000001u, 0x800F0800u, 0x80E40002u, /* mov oC0, r2 */
    0x0000FFFFu  /* end */
};

/* ps_2_0: sample cubemap s0 with 3D direction t0.xyz */
static const uint32_t g_ps20_cubemap[] = {
    0xFFFF0200u, /* ps_2_0 */
    0x0200001Fu, 0x80000000u, 0xB0070000u, /* dcl t0.xyz */
    0x0200001Fu, 0x98000000u, 0xA00F0800u, /* dcl_cube s0 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu  /* end */
};

/* vs_3_0: SM 3.0 dynamic-constant vertex shader (1 c# read per instruction) */
static const uint32_t g_vs30_dyn[] = {
    0xFFFE0300u, /* vs_3_0 */
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
    0x0200001Fu, 0x8000000Au, 0x900F0001u, /* dcl_color    v1 */
    0x0200001Fu, 0x80000000u, 0xE00F0000u, /* dcl_position o0 */
    0x0200001Fu, 0x8000000Au, 0xE00F0001u, /* dcl_color    o1 */
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u, /* mul r0, v0, c0 */
    0x03000002u, 0xE00F0000u, 0x80E40000u, 0xA0E40001u, /* add o0, r0, c1 */
    0x02000001u, 0xE00F0001u, 0x90E40001u, /* mov o1, v1 */
    0x0000FFFFu  /* end */
};

/* ps_3_0: SM 3.0 dynamic-constant pixel shader (1 c# read per instruction) */
static const uint32_t g_ps30_dyn[] = {
    0xFFFF0300u, /* ps_3_0 */
    0x0200001Fu, 0x8000000Au, 0x900F0000u, /* dcl_color v0 */
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u, /* mul r0, v0, c0 */
    0x03000002u, 0x800F0000u, 0x80E40000u, 0xA0E40001u, /* add r0, r0, c1 */
    0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0, r0 */
    0x0000FFFFu  /* end */
};

/* ---- 24-Vertex, 36-Index Unit Cube Geometry (.rodata) ---- */

static const BENCH_CUBE_VERT g_cube_verts[24] = {
    /* +Z front (red-orange) */
    { -1.0f,  1.0f, -1.0f, 1.0f,  0.0f,  0.0f, -1.0f, 0.0f, 0.92f, 0.28f, 0.20f, 1.0f },
    {  1.0f,  1.0f, -1.0f, 1.0f,  0.0f,  0.0f, -1.0f, 0.0f, 0.92f, 0.28f, 0.20f, 1.0f },
    {  1.0f, -1.0f, -1.0f, 1.0f,  0.0f,  0.0f, -1.0f, 0.0f, 0.92f, 0.28f, 0.20f, 1.0f },
    { -1.0f, -1.0f, -1.0f, 1.0f,  0.0f,  0.0f, -1.0f, 0.0f, 0.92f, 0.28f, 0.20f, 1.0f },
    /* -Z back (green) */
    {  1.0f,  1.0f,  1.0f, 1.0f,  0.0f,  0.0f,  1.0f, 0.0f, 0.22f, 0.88f, 0.30f, 1.0f },
    { -1.0f,  1.0f,  1.0f, 1.0f,  0.0f,  0.0f,  1.0f, 0.0f, 0.22f, 0.88f, 0.30f, 1.0f },
    { -1.0f, -1.0f,  1.0f, 1.0f,  0.0f,  0.0f,  1.0f, 0.0f, 0.22f, 0.88f, 0.30f, 1.0f },
    {  1.0f, -1.0f,  1.0f, 1.0f,  0.0f,  0.0f,  1.0f, 0.0f, 0.22f, 0.88f, 0.30f, 1.0f },
    /* +X right (blue) */
    {  1.0f,  1.0f, -1.0f, 1.0f,  1.0f,  0.0f,  0.0f, 0.0f, 0.24f, 0.44f, 0.94f, 1.0f },
    {  1.0f,  1.0f,  1.0f, 1.0f,  1.0f,  0.0f,  0.0f, 0.0f, 0.24f, 0.44f, 0.94f, 1.0f },
    {  1.0f, -1.0f,  1.0f, 1.0f,  1.0f,  0.0f,  0.0f, 0.0f, 0.24f, 0.44f, 0.94f, 1.0f },
    {  1.0f, -1.0f, -1.0f, 1.0f,  1.0f,  0.0f,  0.0f, 0.0f, 0.24f, 0.44f, 0.94f, 1.0f },
    /* -X left (gold) */
    { -1.0f,  1.0f,  1.0f, 1.0f, -1.0f,  0.0f,  0.0f, 0.0f, 0.94f, 0.78f, 0.20f, 1.0f },
    { -1.0f,  1.0f, -1.0f, 1.0f, -1.0f,  0.0f,  0.0f, 0.0f, 0.94f, 0.78f, 0.20f, 1.0f },
    { -1.0f, -1.0f, -1.0f, 1.0f, -1.0f,  0.0f,  0.0f, 0.0f, 0.94f, 0.78f, 0.20f, 1.0f },
    { -1.0f, -1.0f,  1.0f, 1.0f, -1.0f,  0.0f,  0.0f, 0.0f, 0.94f, 0.78f, 0.20f, 1.0f },
    /* +Y top (magenta) */
    { -1.0f,  1.0f,  1.0f, 1.0f,  0.0f,  1.0f,  0.0f, 0.0f, 0.88f, 0.26f, 0.86f, 1.0f },
    {  1.0f,  1.0f,  1.0f, 1.0f,  0.0f,  1.0f,  0.0f, 0.0f, 0.88f, 0.26f, 0.86f, 1.0f },
    {  1.0f,  1.0f, -1.0f, 1.0f,  0.0f,  1.0f,  0.0f, 0.0f, 0.88f, 0.26f, 0.86f, 1.0f },
    { -1.0f,  1.0f, -1.0f, 1.0f,  0.0f,  1.0f,  0.0f, 0.0f, 0.88f, 0.26f, 0.86f, 1.0f },
    /* -Y bottom (teal) */
    { -1.0f, -1.0f, -1.0f, 1.0f,  0.0f, -1.0f,  0.0f, 0.0f, 0.20f, 0.82f, 0.82f, 1.0f },
    {  1.0f, -1.0f, -1.0f, 1.0f,  0.0f, -1.0f,  0.0f, 0.0f, 0.20f, 0.82f, 0.82f, 1.0f },
    {  1.0f, -1.0f,  1.0f, 1.0f,  0.0f, -1.0f,  0.0f, 0.0f, 0.20f, 0.82f, 0.82f, 1.0f },
    { -1.0f, -1.0f,  1.0f, 1.0f,  0.0f, -1.0f,  0.0f, 0.0f, 0.20f, 0.82f, 0.82f, 1.0f }
};

static const uint16_t g_cube_indices[36] = {
     0,  1,  2,   0,  2,  3,
     4,  5,  6,   4,  6,  7,
     8,  9, 10,   8, 10, 11,
    12, 13, 14,  12, 14, 15,
    16, 17, 18,  16, 18, 19,
    20, 21, 22,  20, 22, 23
};

/* Pass 1 Z-buffer check quads in top-left NDC [-0.95..-0.65, +0.95..+0.60] */
static const BENCH_COL_VERT g_z_near_quad[6] = {
    { -0.95f,  0.95f, 0.25f, 1.0f, 0.90f, 0.12f, 0.12f, 1.0f },
    { -0.75f,  0.95f, 0.25f, 1.0f, 0.90f, 0.12f, 0.12f, 1.0f },
    { -0.75f,  0.70f, 0.25f, 1.0f, 0.90f, 0.12f, 0.12f, 1.0f },
    { -0.95f,  0.95f, 0.25f, 1.0f, 0.90f, 0.12f, 0.12f, 1.0f },
    { -0.75f,  0.70f, 0.25f, 1.0f, 0.90f, 0.12f, 0.12f, 1.0f },
    { -0.95f,  0.70f, 0.25f, 1.0f, 0.90f, 0.12f, 0.12f, 1.0f }
};

static const BENCH_COL_VERT g_z_far_quad[6] = {
    { -0.85f,  0.85f, 0.75f, 1.0f, 0.12f, 0.24f, 0.92f, 1.0f },
    { -0.65f,  0.85f, 0.75f, 1.0f, 0.12f, 0.24f, 0.92f, 1.0f },
    { -0.65f,  0.60f, 0.75f, 1.0f, 0.12f, 0.24f, 0.92f, 1.0f },
    { -0.85f,  0.85f, 0.75f, 1.0f, 0.12f, 0.24f, 0.92f, 1.0f },
    { -0.65f,  0.60f, 0.75f, 1.0f, 0.12f, 0.24f, 0.92f, 1.0f },
    { -0.85f,  0.60f, 0.75f, 1.0f, 0.12f, 0.24f, 0.92f, 1.0f }
};

/* Pass 2: 50% alpha cyan plane in front of cube center (z = 0.12) */
static const BENCH_COL_VERT g_alpha_plane[6] = {
    { -0.35f,  0.35f, 0.12f, 1.0f, 0.10f, 0.90f, 0.90f, 0.50f },
    {  0.35f,  0.35f, 0.12f, 1.0f, 0.10f, 0.90f, 0.90f, 0.50f },
    {  0.35f, -0.35f, 0.12f, 1.0f, 0.10f, 0.90f, 0.90f, 0.50f },
    { -0.35f,  0.35f, 0.12f, 1.0f, 0.10f, 0.90f, 0.90f, 0.50f },
    {  0.35f, -0.35f, 0.12f, 1.0f, 0.10f, 0.90f, 0.90f, 0.50f },
    { -0.35f, -0.35f, 0.12f, 1.0f, 0.10f, 0.90f, 0.90f, 0.50f }
};

/* Pass 3a: DXT1 + BGRA8 multi-textured quad (lower-left) */
static const BENCH_TEX_VERT g_multitex_quad[6] = {
    { -0.95f, -0.35f, 0.10f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f },
    { -0.45f, -0.35f, 0.10f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f },
    { -0.45f, -0.95f, 0.10f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f },
    { -0.95f, -0.35f, 0.10f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f },
    { -0.45f, -0.95f, 0.10f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f },
    { -0.95f, -0.95f, 0.10f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f }
};

/* Pass 3b: Cubemap-sampled split quad (lower-right: left half +X face, right half +Y face) */
static const BENCH_TEX_VERT g_cubemap_quad[12] = {
    /* Left half: samples +X face (1, 0, 0) */
    {  0.45f, -0.35f, 0.10f, 1.0f,  1.0f,  0.1f,  0.1f, 0.0f },
    {  0.70f, -0.35f, 0.10f, 1.0f,  1.0f,  0.1f, -0.1f, 0.0f },
    {  0.70f, -0.95f, 0.10f, 1.0f,  1.0f, -0.1f, -0.1f, 0.0f },
    {  0.45f, -0.35f, 0.10f, 1.0f,  1.0f,  0.1f,  0.1f, 0.0f },
    {  0.70f, -0.95f, 0.10f, 1.0f,  1.0f, -0.1f, -0.1f, 0.0f },
    {  0.45f, -0.95f, 0.10f, 1.0f,  1.0f, -0.1f,  0.1f, 0.0f },
    /* Right half: samples +Y face (0, 1, 0) */
    {  0.70f, -0.35f, 0.10f, 1.0f, -0.1f,  1.0f,  0.1f, 0.0f },
    {  0.95f, -0.35f, 0.10f, 1.0f,  0.1f,  1.0f,  0.1f, 0.0f },
    {  0.95f, -0.95f, 0.10f, 1.0f,  0.1f,  1.0f, -0.1f, 0.0f },
    {  0.70f, -0.35f, 0.10f, 1.0f, -0.1f,  1.0f,  0.1f, 0.0f },
    {  0.95f, -0.95f, 0.10f, 1.0f,  0.1f,  1.0f, -0.1f, 0.0f },
    {  0.70f, -0.95f, 0.10f, 1.0f, -0.1f,  1.0f, -0.1f, 0.0f }
};

/* Pass 4: Dynamic constant shader quad (top-right) */
static const BENCH_COL_VERT g_dyn_quad[6] = {
    {  0.55f,  0.95f, 0.10f, 1.0f, 0.40f, 0.30f, 0.50f, 1.0f },
    {  0.95f,  0.95f, 0.10f, 1.0f, 0.40f, 0.30f, 0.50f, 1.0f },
    {  0.95f,  0.55f, 0.10f, 1.0f, 0.40f, 0.30f, 0.50f, 1.0f },
    {  0.55f,  0.95f, 0.10f, 1.0f, 0.40f, 0.30f, 0.50f, 1.0f },
    {  0.95f,  0.55f, 0.10f, 1.0f, 0.40f, 0.30f, 0.50f, 1.0f },
    {  0.55f,  0.55f, 0.10f, 1.0f, 0.40f, 0.30f, 0.50f, 1.0f }
};

/* ---- Global .bss Context (zero large stack frames) ---- */

typedef struct {
    HANDLE    h_out;
    uint32_t  out_bytes;
    int       io_fail;
    uint32_t  frames;
    uint32_t  budget_ms;
    HANDLE    done_ev;
    HANDLE    wd_thread;

    char      line[200];
    size_t    line_len;

    uint32_t  vs_maj, vs_min, ps_maj, ps_min;
    uint32_t  has_sm3;
    uint32_t  is_hw_vp;

    uint32_t  p1_z_ok, c1;
    uint32_t  p2_a_ok, c2;
    uint32_t  p3_t_ok, c3;
    uint32_t  p4_s_ok, c4;
    uint32_t  sm3_ok, c5;
    uint32_t  qev_ok;

    D3DCAPS9              caps;
    D3DPRESENT_PARAMETERS pp;
} BENCH_CTX;

static BENCH_CTX g_b;

/* ---- Freestanding Memory & Math Helpers ---- */

static void b_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = 0u;
}

static void b_copy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
}

static float b_sinf(float x) {
    const float pi = 3.14159265f;
    const float two_pi = 6.28318531f;
    while (x > pi)  x -= two_pi;
    while (x < -pi) x += two_pi;
    float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.00833333f - x2 * 0.00019841f)));
}

static float b_cosf(float x) {
    return b_sinf(x + 1.57079633f);
}

static void b_mat_mul(const float a[16], const float b[16], float out[16]) {
    for (uint32_t r = 0u; r < 4u; ++r) {
        for (uint32_t c = 0u; c < 4u; ++c) {
            out[r * 4u + c] = a[r * 4u + 0u] * b[0u * 4u + c] +
                              a[r * 4u + 1u] * b[1u * 4u + c] +
                              a[r * 4u + 2u] * b[2u * 4u + c] +
                              a[r * 4u + 3u] * b[3u * 4u + c];
        }
    }
}

static void b_build_cube_mvp(float angle, float mvp_rows[16], float light_obj[4]) {
    float cy = b_cosf(angle);
    float sy = b_sinf(angle);
    float cx = b_cosf(angle * 0.65f + 0.35f);
    float sx = b_sinf(angle * 0.65f + 0.35f);

    float ry[16] = {
         cy, 0.0f,  sy, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        -sy, 0.0f,  cy, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    float rx[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f,  cx,  -sx,  0.0f,
        0.0f,  sx,   cx,  0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    float rot[16];
    b_mat_mul(rx, ry, rot);

    /* Translation z = +4.2 (camera at origin looking +Z, LH D3D9). */
    float mv[16];
    b_copy(mv, rot, sizeof(mv));
    mv[11] = 4.2f; /* row 2 col 3 */

    /* Perspective LH: fovY = 60 deg (cot = 1.73205), aspect = 640/480 = 1.33333, zn=0.5, zf=20.0 */
    float fy = 1.7320508f;
    float fx = fy / (640.0f / 480.0f);
    float zn = 0.5f, zf = 20.0f;
    float q = zf / (zf - zn);
    float proj[16] = {
         fx,  0.0f, 0.0f,  0.0f,
        0.0f,  fy,  0.0f,  0.0f,
        0.0f, 0.0f,  q,   -q * zn,
        0.0f, 0.0f, 1.0f,  0.0f
    };
    b_mat_mul(proj, mv, mvp_rows);

    /* Rotate world light direction (-0.4, 0.6, -0.6928) into object space via rot^T. */
    const float lx = -0.40f, ly = 0.60f, lz = -0.69282f;
    light_obj[0] = rot[0] * lx + rot[4] * ly + rot[8]  * lz;
    light_obj[1] = rot[1] * lx + rot[5] * ly + rot[9]  * lz;
    light_obj[2] = rot[2] * lx + rot[6] * ly + rot[10] * lz;
    light_obj[3] = 0.0f;
}

/* ---- Bounded COM1-Safe Output Formatting ---- */

static void lb_reset(const char *tag) {
    g_b.line_len = 0u;
    const char *p = "G73DBENCH ";
    while (*p && g_b.line_len < 180u) g_b.line[g_b.line_len++] = *p++;
    while (*tag && g_b.line_len < 180u) g_b.line[g_b.line_len++] = *tag++;
}

static void lb_putc(char c) {
    if (g_b.line_len < 190u)
        g_b.line[g_b.line_len++] = c;
}

static void lb_puts(const char *s) {
    while (*s) lb_putc(*s++);
}

static void lb_u32(uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) { lb_putc('0'); return; }
    while (v && n < 12u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n--) lb_putc(tmp[n]);
}

static void lb_hex8(uint32_t v) {
    static const char hx[17] = "0123456789ABCDEF";
    for (int s = 28; s >= 0; s -= 4)
        lb_putc(hx[(v >> (uint32_t)s) & 15u]);
}

static void lb_kv_u32(const char *k, uint32_t v) {
    lb_putc(' '); lb_puts(k); lb_putc('='); lb_u32(v);
}

static void lb_kv_hex(const char *k, uint32_t v) {
    lb_putc(' '); lb_puts(k); lb_putc('='); lb_hex8(v);
}

static void lb_kv_tenths(const char *k, uint32_t tenths) {
    lb_putc(' '); lb_puts(k); lb_putc('=');
    lb_u32(tenths / 10u);
    lb_putc('.');
    lb_putc((char)('0' + (tenths % 10u)));
}

static void lb_emit(void) {
    lb_putc('\r');
    lb_putc('\n');
    if (g_b.out_bytes + (uint32_t)g_b.line_len > BENCH_MAX_OUT_BYTES)
        return;
    if (g_b.h_out && g_b.h_out != INVALID_HANDLE_VALUE) {
        DWORD wr = 0u;
        if (!WriteFile(g_b.h_out, g_b.line, (DWORD)g_b.line_len, &wr, NULL))
            g_b.io_fail = 1;
        FlushFileBuffers(g_b.h_out);
    }
    g_b.out_bytes += (uint32_t)g_b.line_len;
}

static LONG WINAPI bench_unhandled_exc(EXCEPTION_POINTERS *ep) {
    uint32_t code = (ep && ep->ExceptionRecord) ? (uint32_t)ep->ExceptionRecord->ExceptionCode : 0u;
    lb_reset("exc");
    lb_kv_hex("code", code);
    lb_emit();
    ExitProcess(BENCH_EXIT_CRASH);
    return EXCEPTION_EXECUTE_HANDLER;
}

static DWORD WINAPI bench_watchdog(LPVOID arg) {
    (void)arg;
    if (WaitForSingleObject(g_b.done_ev, g_b.budget_ms) == WAIT_TIMEOUT) {
        lb_reset("timeout");
        lb_kv_u32("ms", g_b.budget_ms);
        lb_emit();
        ExitProcess(BENCH_EXIT_TIMEOUT);
    }
    return 0u;
}

static LRESULT CALLBACK bench_wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    return DefWindowProcW(h, m, w, l);
}

static int bench_wait_event(IDirect3DQuery9 *q) {
    if (!q)
        return 0;
    if (FAILED(IDirect3DQuery9_Issue(q, D3DISSUE_END)))
        return 0;
    BOOL done = FALSE;
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        HRESULT hr = IDirect3DQuery9_GetData(q, &done, sizeof(done), D3DGETDATA_FLUSH);
        if (hr == S_OK && done)
            return 1;
        if (hr != S_FALSE)
            return 0;
        if (GetTickCount64() - t0 > 5000u)
            return 0;
        Sleep(0);
    }
}

static uint32_t bench_checksum_rect(IDirect3DDevice9Ex *dev,
                                    IDirect3DSurface9 *bb,
                                    IDirect3DSurface9 *sys_surf,
                                    uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                    uint32_t *sample_px_out,
                                    uint32_t sx, uint32_t sy) {
    if (FAILED(IDirect3DDevice9Ex_GetRenderTargetData(dev, bb, sys_surf)))
        return 0u;
    D3DLOCKED_RECT lr;
    b_zero(&lr, sizeof(lr));
    if (FAILED(IDirect3DSurface9_LockRect(sys_surf, &lr, NULL, D3DLOCK_READONLY)))
        return 0u;

    uint32_t hash = 2166136261u;
    const uint8_t *base = (const uint8_t *)lr.pBits;
    for (uint32_t y = y0; y < y0 + h; y += 2u) {
        const uint32_t *row = (const uint32_t *)(base + (size_t)y * (size_t)lr.Pitch);
        for (uint32_t x = x0; x < x0 + w; x += 2u) {
            uint32_t px = row[x] & 0x00FFFFFFu;
            hash = (hash ^ px) * 16777619u;
        }
    }
    if (sample_px_out) {
        const uint32_t *srow = (const uint32_t *)(base + (size_t)sy * (size_t)lr.Pitch);
        *sample_px_out = srow[sx] & 0x00FFFFFFu;
    }
    IDirect3DSurface9_UnlockRect(sys_surf);
    return hash;
}

static void bench_fill_textures(IDirect3DDevice9Ex *dev,
                                IDirect3DTexture9 *tex_dxt1,
                                IDirect3DTexture9 *tex_bgra,
                                IDirect3DCubeTexture9 *tex_cube) {
    D3DLOCKED_RECT lr;
    /* Upload via D3DPOOL_SYSTEMMEM staging + UpdateTexture: D3D9Ex forbids LockRect
     * directly on non-dynamic D3DPOOL_DEFAULT textures. */
    if (tex_dxt1) {
        IDirect3DTexture9 *sys_dxt1 = NULL;
        if (SUCCEEDED(IDirect3DDevice9Ex_CreateTexture(dev, 64u, 64u, 1u, 0u, D3DFMT_DXT1,
                                                       D3DPOOL_SYSTEMMEM, &sys_dxt1, NULL))) {
            if (SUCCEEDED(IDirect3DTexture9_LockRect(sys_dxt1, 0u, &lr, NULL, 0u))) {
                uint8_t *base = (uint8_t *)lr.pBits;
                for (uint32_t by = 0u; by < 16u; ++by) {
                    uint8_t *row = base + (size_t)by * (size_t)lr.Pitch;
                    for (uint32_t bx = 0u; bx < 16u; ++bx) {
                        uint8_t *blk = row + bx * 8u;
                        uint16_t c0 = ((bx ^ by) & 1u) ? 0xF800u : 0x07E0u; /* Red or Green */
                        uint16_t c1 = ((bx + by) & 1u) ? 0x001Fu : 0xFFE0u; /* Blue or Yellow */
                        if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
                        blk[0] = (uint8_t)(c0 & 0xFFu);
                        blk[1] = (uint8_t)(c0 >> 8u);
                        blk[2] = (uint8_t)(c1 & 0xFFu);
                        blk[3] = (uint8_t)(c1 >> 8u);
                        blk[4] = 0x55u;
                        blk[5] = 0xAAu;
                        blk[6] = 0x1Bu;
                        blk[7] = 0xE4u;
                    }
                }
                IDirect3DTexture9_UnlockRect(sys_dxt1, 0u);
                (void)IDirect3DDevice9Ex_UpdateTexture(dev, (IDirect3DBaseTexture9 *)sys_dxt1,
                                                       (IDirect3DBaseTexture9 *)tex_dxt1);
            }
            IDirect3DTexture9_Release(sys_dxt1);
        }
    }

    /* 64x64 BGRA8 high-contrast diagonal stripes */
    if (tex_bgra) {
        IDirect3DTexture9 *sys_bgra = NULL;
        if (SUCCEEDED(IDirect3DDevice9Ex_CreateTexture(dev, 64u, 64u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                       D3DPOOL_SYSTEMMEM, &sys_bgra, NULL))) {
            if (SUCCEEDED(IDirect3DTexture9_LockRect(sys_bgra, 0u, &lr, NULL, 0u))) {
                uint8_t *base = (uint8_t *)lr.pBits;
                for (uint32_t y = 0u; y < 64u; ++y) {
                    uint32_t *row = (uint32_t *)(base + (size_t)y * (size_t)lr.Pitch);
                    for (uint32_t x = 0u; x < 64u; ++x) {
                        uint32_t r = (x * 4u) & 0xFFu;
                        uint32_t g = (y * 4u) & 0xFFu;
                        uint32_t b = (((x ^ y) & 16u) ? 220u : 40u);
                        row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                    }
                }
                IDirect3DTexture9_UnlockRect(sys_bgra, 0u);
                (void)IDirect3DDevice9Ex_UpdateTexture(dev, (IDirect3DBaseTexture9 *)sys_bgra,
                                                       (IDirect3DBaseTexture9 *)tex_bgra);
            }
            IDirect3DTexture9_Release(sys_bgra);
        }
    }

    /* 32x32x6 Cubemap: 6 distinct saturated face colors */
    static const uint32_t face_colors[6] = {
        0xFFE82020u, /* +X Red */
        0xFF20E820u, /* -X Green */
        0xFF2040E8u, /* +Y Blue */
        0xFFE8E820u, /* -Y Yellow */
        0xFFE820E8u, /* +Z Magenta */
        0xFF20E8E8u  /* -Z Cyan */
    };
    if (tex_cube) {
        IDirect3DCubeTexture9 *sys_cube = NULL;
        if (SUCCEEDED(IDirect3DDevice9Ex_CreateCubeTexture(dev, 32u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                           D3DPOOL_SYSTEMMEM, &sys_cube, NULL))) {
            for (uint32_t f = 0u; f < 6u; ++f) {
                if (SUCCEEDED(IDirect3DCubeTexture9_LockRect(sys_cube, (D3DCUBEMAP_FACES)f,
                                                             0u, &lr, NULL, 0u))) {
                    uint8_t *base = (uint8_t *)lr.pBits;
                    for (uint32_t y = 0u; y < 32u; ++y) {
                        uint32_t *row = (uint32_t *)(base + (size_t)y * (size_t)lr.Pitch);
                        for (uint32_t x = 0u; x < 32u; ++x)
                            row[x] = face_colors[f];
                    }
                    IDirect3DCubeTexture9_UnlockRect(sys_cube, (D3DCUBEMAP_FACES)f, 0u);
                }
            }
            (void)IDirect3DDevice9Ex_UpdateTexture(dev, (IDirect3DBaseTexture9 *)sys_cube,
                                                   (IDirect3DBaseTexture9 *)tex_cube);
            IDirect3DCubeTexture9_Release(sys_cube);
        }
    }
}

static void bench_parse_cli(void) {
    g_b.frames = BENCH_DEFAULT_FRAMES;
    g_b.budget_ms = BENCH_DEFAULT_MS;
    const WCHAR *cmd = GetCommandLineW();
    if (!cmd)
        return;
    while (*cmd) {
        if (cmd[0] == L'-' && cmd[1] == L'-' &&
            cmd[2] == L'f' && cmd[3] == L'r' && cmd[4] == L'a' &&
            cmd[5] == L'm' && cmd[6] == L'e' && cmd[7] == L's' && cmd[8] == L'=') {
            uint32_t v = 0u;
            const WCHAR *p = cmd + 9;
            while (*p >= L'0' && *p <= L'9') {
                v = v * 10u + (uint32_t)(*p - L'0');
                p++;
            }
            if (v >= 1u && v <= 600u)
                g_b.frames = v;
        }
        cmd++;
    }
}

static uint32_t bench_run(void) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(bench_unhandled_exc);

    g_b.h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    bench_parse_cli();

    g_b.done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_b.done_ev)
        g_b.wd_thread = CreateThread(NULL, 65536u, bench_watchdog, NULL, 0, NULL);

    HMODULE h_d3d9 = LoadLibraryW(L"d3d9.dll");
    PFN_Direct3DCreate9Ex p_create9ex =
        h_d3d9 ? (PFN_Direct3DCreate9Ex)(void *)GetProcAddress(h_d3d9, "Direct3DCreate9Ex")
               : NULL;
    if (!p_create9ex) {
        lb_reset("err");
        lb_kv_u32("d3d9ex", 0u);
        lb_emit();
        return BENCH_EXIT_FAIL;
    }

    WNDCLASSW wc;
    b_zero(&wc, sizeof(wc));
    wc.lpfnWndProc = bench_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"G73DBenchWnd";
    ATOM atom = RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_NOACTIVATE, L"G73DBenchWnd", L"G73D",
                                WS_POPUP, 0, 0, (int)BENCH_W, (int)BENCH_H,
                                NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        if (atom) UnregisterClassW(L"G73DBenchWnd", wc.hInstance);
        return BENCH_EXIT_FAIL;
    }
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    IDirect3D9Ex *d3d = NULL;
    IDirect3DDevice9Ex *dev = NULL;
    IDirect3DSurface9 *bb = NULL;
    IDirect3DSurface9 *sys_surf = NULL;
    IDirect3DQuery9 *qev = NULL;
    IDirect3DVertexBuffer9 *vb_cube = NULL;
    IDirect3DIndexBuffer9 *ib_cube = NULL;
    IDirect3DVertexDeclaration9 *vd_cube = NULL, *vd_tex = NULL, *vd_col = NULL;
    IDirect3DVertexShader9 *vs_cube = NULL, *vs_col = NULL, *vs_tex = NULL, *vs_sm3 = NULL;
    IDirect3DPixelShader9 *ps_tint = NULL, *ps_mtex = NULL, *ps_cube = NULL, *ps_sm3 = NULL;
    IDirect3DTexture9 *tex_dxt1 = NULL, *tex_bgra = NULL;
    IDirect3DCubeTexture9 *tex_cubemap = NULL;

    uint32_t ok_all = 0u;

    if (FAILED(p_create9ex(D3D_SDK_VERSION, &d3d)) || !d3d)
        goto cleanup;

    b_zero(&g_b.caps, sizeof(g_b.caps));
    if (FAILED(IDirect3D9Ex_GetDeviceCaps(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &g_b.caps)))
        goto cleanup;

    g_b.vs_maj = D3DSHADER_VERSION_MAJOR(g_b.caps.VertexShaderVersion);
    g_b.vs_min = D3DSHADER_VERSION_MINOR(g_b.caps.VertexShaderVersion);
    g_b.ps_maj = D3DSHADER_VERSION_MAJOR(g_b.caps.PixelShaderVersion);
    g_b.ps_min = D3DSHADER_VERSION_MINOR(g_b.caps.PixelShaderVersion);
    g_b.has_sm3 = (g_b.vs_maj >= 3u && g_b.ps_maj >= 3u) ? 1u : 0u;

    b_zero(&g_b.pp, sizeof(g_b.pp));
    g_b.pp.Windowed = TRUE;
    g_b.pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    g_b.pp.BackBufferWidth = BENCH_W;
    g_b.pp.BackBufferHeight = BENCH_H;
    g_b.pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    g_b.pp.BackBufferCount = 1u;
    g_b.pp.EnableAutoDepthStencil = TRUE;
    g_b.pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    g_b.pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    DWORD vp_flags = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES;
    if (SUCCEEDED(IDirect3D9Ex_CreateDeviceEx(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                              hwnd, vp_flags, &g_b.pp, NULL, &dev))) {
        g_b.is_hw_vp = 1u;
    } else {
        vp_flags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES;
        if (FAILED(IDirect3D9Ex_CreateDeviceEx(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                               hwnd, vp_flags, &g_b.pp, NULL, &dev)))
            goto cleanup;
        g_b.is_hw_vp = 0u;
    }

    lb_reset("init");
    lb_kv_u32("w", BENCH_W);
    lb_kv_u32("h", BENCH_H);
    lb_puts(g_b.is_hw_vp ? " vp=hw" : " vp=sw");
    lb_puts(" vs="); lb_u32(g_b.vs_maj); lb_putc('.'); lb_u32(g_b.vs_min);
    lb_puts(" ps="); lb_u32(g_b.ps_maj); lb_putc('.'); lb_u32(g_b.ps_min);
    lb_kv_u32("sm3", g_b.has_sm3);
    lb_emit();

    if (FAILED(IDirect3DDevice9Ex_GetBackBuffer(dev, 0u, 0u, D3DBACKBUFFER_TYPE_MONO, &bb)) ||
        FAILED(IDirect3DDevice9Ex_CreateOffscreenPlainSurface(dev, BENCH_W, BENCH_H,
                                                              D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM,
                                                              &sys_surf, NULL)) ||
        FAILED(IDirect3DDevice9Ex_CreateQuery(dev, D3DQUERYTYPE_EVENT, &qev)))
        goto cleanup;

    /* Create vertex/index buffers, vertex declarations, shaders, and textures. */
    if (FAILED(IDirect3DDevice9Ex_CreateVertexBuffer(dev, sizeof(g_cube_verts), 0u, 0u,
                                                     D3DPOOL_DEFAULT, &vb_cube, NULL)) ||
        FAILED(IDirect3DDevice9Ex_CreateIndexBuffer(dev, sizeof(g_cube_indices), 0u, D3DFMT_INDEX16,
                                                    D3DPOOL_DEFAULT, &ib_cube, NULL)))
        goto cleanup;

    {
        void *vp = NULL;
        if (SUCCEEDED(IDirect3DVertexBuffer9_Lock(vb_cube, 0u, sizeof(g_cube_verts), &vp, 0u))) {
            b_copy(vp, g_cube_verts, sizeof(g_cube_verts));
            IDirect3DVertexBuffer9_Unlock(vb_cube);
        }
        if (SUCCEEDED(IDirect3DIndexBuffer9_Lock(ib_cube, 0u, sizeof(g_cube_indices), &vp, 0u))) {
            b_copy(vp, g_cube_indices, sizeof(g_cube_indices));
            IDirect3DIndexBuffer9_Unlock(ib_cube);
        }
    }

    if (FAILED(IDirect3DDevice9Ex_CreateVertexDeclaration(dev, g_decl_cube, &vd_cube)) ||
        FAILED(IDirect3DDevice9Ex_CreateVertexDeclaration(dev, g_decl_tex, &vd_tex)) ||
        FAILED(IDirect3DDevice9Ex_CreateVertexDeclaration(dev, g_decl_col, &vd_col)) ||
        FAILED(IDirect3DDevice9Ex_CreateVertexShader(dev, (const DWORD *)g_vs20_cube, &vs_cube)) ||
        FAILED(IDirect3DDevice9Ex_CreateVertexShader(dev, (const DWORD *)g_vs20_col, &vs_col)) ||
        FAILED(IDirect3DDevice9Ex_CreateVertexShader(dev, (const DWORD *)g_vs20_tex, &vs_tex)) ||
        FAILED(IDirect3DDevice9Ex_CreatePixelShader(dev, (const DWORD *)g_ps20_tint, &ps_tint)) ||
        FAILED(IDirect3DDevice9Ex_CreatePixelShader(dev, (const DWORD *)g_ps20_multitex, &ps_mtex)) ||
        FAILED(IDirect3DDevice9Ex_CreatePixelShader(dev, (const DWORD *)g_ps20_cubemap, &ps_cube)))
        goto cleanup;

    if (g_b.has_sm3) {
        if (FAILED(IDirect3DDevice9Ex_CreateVertexShader(dev, (const DWORD *)g_vs30_dyn, &vs_sm3)) ||
            FAILED(IDirect3DDevice9Ex_CreatePixelShader(dev, (const DWORD *)g_ps30_dyn, &ps_sm3))) {
            if (vs_sm3) { IDirect3DVertexShader9_Release(vs_sm3); vs_sm3 = NULL; }
            if (ps_sm3) { IDirect3DPixelShader9_Release(ps_sm3); ps_sm3 = NULL; }
        }
    }

    if (FAILED(IDirect3DDevice9Ex_CreateTexture(dev, 64u, 64u, 1u, 0u, D3DFMT_DXT1,
                                                D3DPOOL_DEFAULT, &tex_dxt1, NULL)) ||
        FAILED(IDirect3DDevice9Ex_CreateTexture(dev, 64u, 64u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                D3DPOOL_DEFAULT, &tex_bgra, NULL)) ||
        FAILED(IDirect3DDevice9Ex_CreateCubeTexture(dev, 32u, 1u, 0u, D3DFMT_A8R8G8B8,
                                                    D3DPOOL_DEFAULT, &tex_cubemap, NULL)))
        goto cleanup;

    bench_fill_textures(dev, tex_dxt1, tex_bgra, tex_cubemap);

    /* ---- Deterministic Frame-0 Multi-Pass Verification ---- */
    static const float id_scale[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    static const float zero_v4[4]  = { 0.0f, 0.0f, 0.0f, 0.0f };
    static const float light_k[4]  = { 0.0f, 0.25f, 0.75f, 1.0f };

    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_CCW);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);

    /* Pass 1: Indexed lit 3D cube + near/far Z-buffer occlusion check */
    IDirect3DDevice9Ex_Clear(dev, 0u, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                             0xFF101824u, 1.0f, 0u);
    IDirect3DDevice9Ex_BeginScene(dev);
    {
        float mvp[16], light_obj[4];
        b_build_cube_mvp(0.35f, mvp, light_obj);
        IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_cube);
        IDirect3DDevice9Ex_SetStreamSource(dev, 0u, vb_cube, 0u, sizeof(BENCH_CUBE_VERT));
        IDirect3DDevice9Ex_SetIndices(dev, ib_cube);
        IDirect3DDevice9Ex_SetVertexShader(dev, vs_cube);
        IDirect3DDevice9Ex_SetPixelShader(dev, ps_tint);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, mvp, 4u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 4u, light_obj, 1u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 5u, light_k, 1u);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, id_scale, 1u);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, zero_v4, 1u);
        IDirect3DDevice9Ex_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0u, 24u, 0u, 12u);

        /* Z-test near red quad (z=0.25) followed by overlapping far blue quad (z=0.75) */
        IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_col);
        IDirect3DDevice9Ex_SetVertexShader(dev, vs_col);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, id_scale, 1u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 1u, zero_v4, 1u);
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_z_near_quad, sizeof(BENCH_COL_VERT));
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_z_far_quad, sizeof(BENCH_COL_VERT));
    }
    IDirect3DDevice9Ex_EndScene(dev);
    g_b.qev_ok = (uint32_t)bench_wait_event(qev);

    uint32_t px_center_before = 0u, px_z_overlap = 0u, px_z_far = 0u;
    g_b.c1 = bench_checksum_rect(dev, bb, sys_surf, 16u, 12u, 608u, 456u,
                                 &px_center_before, 320u, 240u);
    (void)bench_checksum_rect(dev, bb, sys_surf, 16u, 12u, 96u, 80u, &px_z_overlap, 64u, 52u);
    (void)bench_checksum_rect(dev, bb, sys_surf, 16u, 12u, 96u, 80u, &px_z_far, 96u, 80u);
    {
        uint32_t r_ov = (px_z_overlap >> 16u) & 0xFFu;
        uint32_t b_ov = px_z_overlap & 0xFFu;
        uint32_t r_fa = (px_z_far >> 16u) & 0xFFu;
        uint32_t b_fa = px_z_far & 0xFFu;
        g_b.p1_z_ok = (r_ov > 180u && b_ov < 60u && b_fa > 180u && r_fa < 60u &&
                       px_center_before != 0x00101824u) ? 1u : 0u;
    }

    /* Pass 2: Semi-transparent alpha-blended plane (SRCALPHA / INVSRCALPHA) over cube */
    IDirect3DDevice9Ex_BeginScene(dev);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_BLENDOP, D3DBLENDOP_ADD);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_col);
    IDirect3DDevice9Ex_SetVertexShader(dev, vs_col);
    IDirect3DDevice9Ex_SetPixelShader(dev, ps_tint);
    IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, id_scale, 1u);
    IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 1u, zero_v4, 1u);
    IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, id_scale, 1u);
    IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, zero_v4, 1u);
    IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_alpha_plane, sizeof(BENCH_COL_VERT));
    IDirect3DDevice9Ex_EndScene(dev);
    (void)bench_wait_event(qev);

    uint32_t px_center_after = 0u;
    g_b.c2 = bench_checksum_rect(dev, bb, sys_surf, 208u, 156u, 224u, 168u,
                                 &px_center_after, 320u, 240u);
    {
        uint32_t g_bef = (px_center_before >> 8u) & 0xFFu;
        uint32_t g_aft = (px_center_after  >> 8u) & 0xFFu;
        g_b.p2_a_ok = (px_center_after != px_center_before && g_aft > g_bef + 16u) ? 1u : 0u;
    }

    /* Pass 3: DXT1 + BGRA8 multi-textured quad + Cubemap-sampled quad */
    IDirect3DDevice9Ex_BeginScene(dev);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
    IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_tex);
    IDirect3DDevice9Ex_SetVertexShader(dev, vs_tex);
    IDirect3DDevice9Ex_SetPixelShader(dev, ps_mtex);
    IDirect3DDevice9Ex_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex_dxt1);
    IDirect3DDevice9Ex_SetTexture(dev, 1u, (IDirect3DBaseTexture9 *)tex_bgra);
    for (uint32_t s = 0u; s < 2u; ++s) {
        IDirect3DDevice9Ex_SetSamplerState(dev, s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice9Ex_SetSamplerState(dev, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice9Ex_SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        IDirect3DDevice9Ex_SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    }
    {
        static const float blend_w[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, blend_w, 1u);
    }
    IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_multitex_quad, sizeof(BENCH_TEX_VERT));

    /* Cubemap quad (+X red on left half, +Y blue on right half) */
    IDirect3DDevice9Ex_SetPixelShader(dev, ps_cube);
    IDirect3DDevice9Ex_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex_cubemap);
    IDirect3DDevice9Ex_SetTexture(dev, 1u, NULL);
    IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 4u, g_cubemap_quad, sizeof(BENCH_TEX_VERT));
    IDirect3DDevice9Ex_SetTexture(dev, 0u, NULL);
    IDirect3DDevice9Ex_EndScene(dev);
    (void)bench_wait_event(qev);

    uint32_t px_mtex = 0u, px_cube_l = 0u, px_cube_r = 0u;
    uint32_t c3_a = bench_checksum_rect(dev, bb, sys_surf, 20u, 330u, 150u, 130u, &px_mtex, 96u, 396u);
    uint32_t c3_b = bench_checksum_rect(dev, bb, sys_surf, 468u, 330u, 150u, 130u, &px_cube_l, 504u, 396u);
    (void)bench_checksum_rect(dev, bb, sys_surf, 468u, 330u, 150u, 130u, &px_cube_r, 584u, 396u);
    g_b.c3 = c3_a ^ (c3_b * 16777619u);
    {
        uint32_t cl_r = (px_cube_l >> 16u) & 0xFFu, cl_b = px_cube_l & 0xFFu;
        uint32_t cr_r = (px_cube_r >> 16u) & 0xFFu, cr_b = px_cube_r & 0xFFu;
        g_b.p3_t_ok = (px_mtex != 0x00101824u && cl_r > 180u && cl_b < 60u &&
                       cr_b > 180u && cr_r < 60u) ? 1u : 0u;
    }

    /* Pass 4: Dynamic shader constants (vs_2_0/ps_2_0 + optional vs_3_0/ps_3_0) */
    uint32_t px_s_a = 0u, px_s_b = 0u;
    static const float tint_a[4] = { 0.50f, 0.10f, 0.05f, 0.0f };
    static const float tint_b[4] = { 0.05f, 0.55f, 0.25f, 0.0f };

    IDirect3DDevice9Ex_BeginScene(dev);
    IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_col);
    IDirect3DDevice9Ex_SetVertexShader(dev, vs_col);
    IDirect3DDevice9Ex_SetPixelShader(dev, ps_tint);
    IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, id_scale, 1u);
    IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 1u, zero_v4, 1u);
    IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, id_scale, 1u);
    IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, tint_a, 1u);
    IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_dyn_quad, sizeof(BENCH_COL_VERT));
    IDirect3DDevice9Ex_EndScene(dev);
    (void)bench_wait_event(qev);
    uint32_t c4_a = bench_checksum_rect(dev, bb, sys_surf, 500u, 16u, 120u, 90u, &px_s_a, 560u, 60u);

    IDirect3DDevice9Ex_BeginScene(dev);
    IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, tint_b, 1u);
    IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_dyn_quad, sizeof(BENCH_COL_VERT));
    IDirect3DDevice9Ex_EndScene(dev);
    (void)bench_wait_event(qev);
    uint32_t c4_b = bench_checksum_rect(dev, bb, sys_surf, 500u, 16u, 120u, 90u, &px_s_b, 560u, 60u);
    g_b.c4 = c4_a ^ (c4_b * 16777619u);
    g_b.p4_s_ok = (c4_a != c4_b && px_s_a != px_s_b) ? 1u : 0u;

    if (vs_sm3 && ps_sm3) {
        uint32_t px_sm3 = 0u;
        static const float sm3_add[4] = { 0.45f, 0.35f, 0.15f, 0.0f };
        IDirect3DDevice9Ex_BeginScene(dev);
        IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_col);
        IDirect3DDevice9Ex_SetVertexShader(dev, vs_sm3);
        IDirect3DDevice9Ex_SetPixelShader(dev, ps_sm3);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, id_scale, 1u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 1u, zero_v4, 1u);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, id_scale, 1u);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, sm3_add, 1u);
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_dyn_quad, sizeof(BENCH_COL_VERT));
        IDirect3DDevice9Ex_EndScene(dev);
        (void)bench_wait_event(qev);
        g_b.c5 = bench_checksum_rect(dev, bb, sys_surf, 500u, 16u, 120u, 90u, &px_sm3, 560u, 60u);
        g_b.sm3_ok = (g_b.c5 != 0u && px_sm3 != px_s_b) ? 1u : 0u;
    }

    lb_reset("pass");
    lb_kv_u32("p1", g_b.p1_z_ok); lb_kv_hex("c1", g_b.c1);
    lb_kv_u32("p2", g_b.p2_a_ok); lb_kv_hex("c2", g_b.c2);
    lb_kv_u32("p3", g_b.p3_t_ok); lb_kv_hex("c3", g_b.c3);
    lb_kv_u32("p4", g_b.p4_s_ok); lb_kv_hex("c4", g_b.c4);
    lb_kv_u32("sm3ok", g_b.sm3_ok);
    lb_emit();

    /* ---- Timed Multi-Pass FPS & Triangles/sec Benchmark (Event Fence Synced) ---- */
    LARGE_INTEGER freq = {0}, t_start = {0}, t_end = {0};
    QueryPerformanceFrequency(&freq);

    uint32_t total_iters = BENCH_WARMUP_FRAMES + g_b.frames;
    uint32_t draws_per_frame = (vs_sm3 && ps_sm3) ? 7u : 6u;
    uint32_t tris_per_frame = 12u + 2u + 2u + 2u + 2u + 4u + ((vs_sm3 && ps_sm3) ? 2u : 0u);

    for (uint32_t f = 0u; f < total_iters; ++f) {
        if (f == BENCH_WARMUP_FRAMES)
            QueryPerformanceCounter(&t_start);

        float angle = 0.35f + (float)f * 0.08f;
        float mvp[16], light_obj[4];
        b_build_cube_mvp(angle, mvp, light_obj);
        float pulse = 0.25f + 0.50f * (0.5f + 0.5f * b_sinf(angle));
        float dyn_c[4] = { pulse, 1.0f - pulse, 0.3f, 1.0f };

        IDirect3DDevice9Ex_Clear(dev, 0u, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                                 0xFF101824u, 1.0f, 0u);
        IDirect3DDevice9Ex_BeginScene(dev);

        /* Cube */
        IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
        IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
        IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_cube);
        IDirect3DDevice9Ex_SetStreamSource(dev, 0u, vb_cube, 0u, sizeof(BENCH_CUBE_VERT));
        IDirect3DDevice9Ex_SetIndices(dev, ib_cube);
        IDirect3DDevice9Ex_SetVertexShader(dev, vs_cube);
        IDirect3DDevice9Ex_SetPixelShader(dev, ps_tint);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, mvp, 4u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 4u, light_obj, 1u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 5u, light_k, 1u);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, id_scale, 1u);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, zero_v4, 1u);
        IDirect3DDevice9Ex_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0u, 24u, 0u, 12u);

        /* Near/Far Z quads */
        IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_col);
        IDirect3DDevice9Ex_SetVertexShader(dev, vs_col);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, id_scale, 1u);
        IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 1u, zero_v4, 1u);
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_z_near_quad, sizeof(BENCH_COL_VERT));
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_z_far_quad, sizeof(BENCH_COL_VERT));

        /* Alpha plane */
        IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
        IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_alpha_plane, sizeof(BENCH_COL_VERT));

        /* Multi-tex + Cubemap */
        IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
        IDirect3DDevice9Ex_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
        IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_tex);
        IDirect3DDevice9Ex_SetVertexShader(dev, vs_tex);
        IDirect3DDevice9Ex_SetPixelShader(dev, ps_mtex);
        IDirect3DDevice9Ex_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex_dxt1);
        IDirect3DDevice9Ex_SetTexture(dev, 1u, (IDirect3DBaseTexture9 *)tex_bgra);
        IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, dyn_c, 1u);
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_multitex_quad, sizeof(BENCH_TEX_VERT));

        IDirect3DDevice9Ex_SetPixelShader(dev, ps_cube);
        IDirect3DDevice9Ex_SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)tex_cubemap);
        IDirect3DDevice9Ex_SetTexture(dev, 1u, NULL);
        IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 4u, g_cubemap_quad, sizeof(BENCH_TEX_VERT));
        IDirect3DDevice9Ex_SetTexture(dev, 0u, NULL);

        if (vs_sm3 && ps_sm3) {
            IDirect3DDevice9Ex_SetVertexDeclaration(dev, vd_col);
            IDirect3DDevice9Ex_SetVertexShader(dev, vs_sm3);
            IDirect3DDevice9Ex_SetPixelShader(dev, ps_sm3);
            IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 0u, id_scale, 1u);
            IDirect3DDevice9Ex_SetVertexShaderConstantF(dev, 1u, zero_v4, 1u);
            IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 0u, id_scale, 1u);
            IDirect3DDevice9Ex_SetPixelShaderConstantF(dev, 1u, dyn_c, 1u);
            IDirect3DDevice9Ex_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2u, g_dyn_quad, sizeof(BENCH_COL_VERT));
        }

        IDirect3DDevice9Ex_EndScene(dev);
        (void)IDirect3DDevice9Ex_PresentEx(dev, NULL, NULL, NULL, NULL, 0u);
        if (!bench_wait_event(qev))
            g_b.qev_ok = 0u;
    }
    QueryPerformanceCounter(&t_end);

    uint64_t dt_ms = 1ull;
    if (freq.QuadPart > 0 && t_end.QuadPart > t_start.QuadPart) {
        dt_ms = (uint64_t)(t_end.QuadPart - t_start.QuadPart) * 1000ull / (uint64_t)freq.QuadPart;
        if (dt_ms == 0ull) dt_ms = 1ull;
    }
    uint32_t fps_x10 = (uint32_t)(((uint64_t)g_b.frames * 10000ull) / dt_ms);
    uint64_t total_tris = (uint64_t)g_b.frames * (uint64_t)tris_per_frame;
    uint32_t ktri_x10 = (uint32_t)((total_tris * 10ull) / dt_ms);

    lb_reset("perf");
    lb_kv_u32("f", g_b.frames);
    lb_kv_u32("ms", (uint32_t)dt_ms);
    lb_kv_tenths("fps", fps_x10);
    lb_kv_tenths("ktris", ktri_x10);
    lb_kv_u32("draws", g_b.frames * draws_per_frame);
    lb_kv_u32("qev", g_b.qev_ok);
    lb_emit();

    ok_all = (g_b.p1_z_ok && g_b.p2_a_ok && g_b.p3_t_ok && g_b.p4_s_ok && g_b.qev_ok &&
              (!g_b.has_sm3 || g_b.sm3_ok)) ? 1u : 0u;

cleanup:
    if (tex_cubemap) IDirect3DCubeTexture9_Release(tex_cubemap);
    if (tex_bgra)    IDirect3DTexture9_Release(tex_bgra);
    if (tex_dxt1)    IDirect3DTexture9_Release(tex_dxt1);
    if (ps_sm3)      IDirect3DPixelShader9_Release(ps_sm3);
    if (vs_sm3)      IDirect3DVertexShader9_Release(vs_sm3);
    if (ps_cube)     IDirect3DPixelShader9_Release(ps_cube);
    if (ps_mtex)     IDirect3DPixelShader9_Release(ps_mtex);
    if (ps_tint)     IDirect3DPixelShader9_Release(ps_tint);
    if (vs_tex)      IDirect3DVertexShader9_Release(vs_tex);
    if (vs_col)      IDirect3DVertexShader9_Release(vs_col);
    if (vs_cube)     IDirect3DVertexShader9_Release(vs_cube);
    if (vd_col)      IDirect3DVertexDeclaration9_Release(vd_col);
    if (vd_tex)      IDirect3DVertexDeclaration9_Release(vd_tex);
    if (vd_cube)     IDirect3DVertexDeclaration9_Release(vd_cube);
    if (ib_cube)     IDirect3DIndexBuffer9_Release(ib_cube);
    if (vb_cube)     IDirect3DVertexBuffer9_Release(vb_cube);
    if (qev)         IDirect3DQuery9_Release(qev);
    if (sys_surf)    IDirect3DSurface9_Release(sys_surf);
    if (bb)          IDirect3DSurface9_Release(bb);
    if (dev)         IDirect3DDevice9Ex_Release(dev);
    if (d3d)         IDirect3D9Ex_Release(d3d);
    if (hwnd)        DestroyWindow(hwnd);
    if (atom)        UnregisterClassW(L"G73DBenchWnd", wc.hInstance);
    if (h_d3d9)      FreeLibrary(h_d3d9);

    if (g_b.done_ev) {
        SetEvent(g_b.done_ev);
        if (g_b.wd_thread) {
            WaitForSingleObject(g_b.wd_thread, 1000u);
            CloseHandle(g_b.wd_thread);
        }
        CloseHandle(g_b.done_ev);
    }

    uint32_t rc = g_b.io_fail ? BENCH_EXIT_IO : (ok_all ? BENCH_EXIT_PASS : BENCH_EXIT_FAIL);
    lb_reset("end");
    lb_kv_u32("ok", ok_all);
    lb_kv_u32("rc", rc);
    lb_kv_u32("bytes", g_b.out_bytes);
    lb_emit();
    return rc;
}

void entry(void) {
    ExitProcess(bench_run());
}
