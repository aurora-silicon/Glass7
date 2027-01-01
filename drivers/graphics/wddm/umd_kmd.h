/* Shared UMD <-> KMD allocation metadata and UMD internal state definitions.
 * Built strictly for Windows 7 SP1 x64 WDDM 1.1 (D3D_UMD_INTERFACE_VERSION_WIN7).
 */
#ifndef G7_UMD_KMD_H
#define G7_UMD_KMD_H

#include <stddef.h>
#include <stdint.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include <d3dumddi.h>

#if !defined(D3D_UMD_INTERFACE_VERSION) || \
    (D3D_UMD_INTERFACE_VERSION != D3D_UMD_INTERFACE_VERSION_WIN7)
#error "g7umd.dll must be built with D3D_UMD_INTERFACE_VERSION=D3D_UMD_INTERFACE_VERSION_WIN7"
#endif

/* Exact mirror of SURFACE in drivers/graphics/wddm/memory.inc (32 bytes). */
#define G7_KMD_STDALLOC_SHAREDPRIMARY 1u
#define G7_KMD_STDALLOC_SHADOW        2u
#define G7_KMD_STDALLOC_STAGING       3u
#define G7_KMD_STDALLOC_GDI           4u

#define G7_KMD_MAX_DIM                4096u
#define G7_KMD_MAX_TEX_DIM            2048u
#define G7_KMD_MAX_SURFACE_BYTES      (16u * 1024u * 1024u)

typedef struct {
    UINT            type;
    UINT            width;
    UINT            height;
    UINT            pitch;
    UINT            usage;
    D3DDDIFORMAT    format;
    D3DDDI_RATIONAL refresh;
} G7_KMD_SURFACE;

_Static_assert(sizeof(G7_KMD_SURFACE) == 32u, "G7_KMD_SURFACE must match memory.inc SURFACE");
_Static_assert(offsetof(G7_KMD_SURFACE, type) == 0u, "type offset");
_Static_assert(offsetof(G7_KMD_SURFACE, width) == 4u, "width offset");
_Static_assert(offsetof(G7_KMD_SURFACE, height) == 8u, "height offset");
_Static_assert(offsetof(G7_KMD_SURFACE, pitch) == 12u, "pitch offset");
_Static_assert(offsetof(G7_KMD_SURFACE, usage) == 16u, "usage offset");
_Static_assert(offsetof(G7_KMD_SURFACE, format) == 20u, "format offset");
_Static_assert(offsetof(G7_KMD_SURFACE, refresh) == 24u, "refresh offset");

/* Win7 x64 WDDM 1.1 UMD DDI ABI layout assertions (guards against WDK version drift). */
_Static_assert(sizeof(D3DDDIARG_OPENADAPTER) == 40u, "Win7 x64 D3DDDIARG_OPENADAPTER size");
_Static_assert(sizeof(D3DDDI_ADAPTERFUNCS) == 24u, "Win7 x64 D3DDDI_ADAPTERFUNCS size");
_Static_assert(sizeof(D3DDDI_ADAPTERCALLBACKS) == 16u, "Win7 x64 D3DDDI_ADAPTERCALLBACKS size");
_Static_assert(sizeof(D3DDDI_DEVICECALLBACKS) == 176u, "Win7 x64 D3DDDI_DEVICECALLBACKS size");
_Static_assert(sizeof(D3DDDI_DEVICEFUNCS) == 968u, "Win7 x64 D3DDDI_DEVICEFUNCS size");
_Static_assert(sizeof(D3DCAPS9) == 304u, "Win7 x64 D3DCAPS9 size");
_Static_assert(sizeof(FORMATOP) == 20u, "Win7 x64 FORMATOP size");

/* D3DCLEAR_COMPUTERECTS (from d3dhal.h; kept local to avoid pulling ddraw.h). */
#ifndef D3DCLEAR_COMPUTERECTS
#define D3DCLEAR_COMPUTERECTS 0x00000008u
#endif

/* D3D9Ex residency status codes (from d3d9.h). */
#ifndef S_NOT_RESIDENT
#define S_NOT_RESIDENT              MAKE_HRESULT(0, _FACD3DDDI, 2165)
#endif
#ifndef S_RESIDENT_IN_SHARED_MEMORY
#define S_RESIDENT_IN_SHARED_MEMORY MAKE_HRESULT(0, _FACD3DDDI, 2166)
#endif

/* D3DHAL_STATESET operations (from d3dhal.h). */
#define G7_STATESET_BEGIN   0u
#define G7_STATESET_END     1u
#define G7_STATESET_DELETE  2u
#define G7_STATESET_EXECUTE 3u
#define G7_STATESET_CAPTURE 4u
#define G7_STATESET_CREATE  5u

/* Driver-only definitions from d3dhal.h. That header also pulls in the
 * legacy DirectDraw DDI, which conflicts with the WDDM definitions. */
#define G7_D3DPMISCCAPS_FOGINFVF 0x00002000u
#define G7_D3DFVF_FOG           0x00002000u

/* Limits for bounded UMD objects. */
#define G7_MAX_SUBRESOURCES   16u
#ifdef G7_LAB_PS20
/* Win7 validates at least eight vertex streams for vs_2_0. Size all
 * bindings, range checks and saved state together with the reported cap. */
#define G7_MAX_STREAMS        8u
#else
#define G7_MAX_STREAMS        4u
#endif
#define G7_MAX_TEX_STAGES     8u
#define G7_MAX_VDECL_ELEMENTS 32u
#define G7_MAX_RENDER_STATES  256u
#define G7_MAX_TSS_STATES     36u
#define G7_MAX_BUFFER_BYTES   (32u * 1024u * 1024u)
#ifdef G7_LAB_PS20
#define G7_MAX_VS_CONSTS      256u
#define G7_MAX_VS_INPUTS      16u
#define G7_MAX_VS_DEFS        32u
#endif

#define G7_MAGIC_ADAPTER      0x41374755u /* 'UG7A' */
#define G7_MAGIC_DEVICE       0x44374755u /* 'UG7D' */
#define G7_MAGIC_RESOURCE     0x52374755u /* 'UG7R' */
#define G7_MAGIC_VDECL        0x56374755u /* 'UG7V' */
#define G7_MAGIC_QUERY        0x51374755u /* 'UG7Q' */
#define G7_MAGIC_STATEBLOCK   0x53374755u /* 'UG7S' */
#ifdef G7_LAB_PS20
#define G7_MAGIC_VSHADER      0x53563755u /* 'U7VS' */
#endif

typedef struct G7_ADAPTER_S    G7_ADAPTER;
typedef struct G7_DEVICE_S     G7_DEVICE;
typedef struct G7_RESOURCE_S   G7_RESOURCE;
typedef struct G7_VDECL_S      G7_VDECL;
typedef struct G7_QUERY_S      G7_QUERY;
typedef struct G7_STATEBLOCK_S G7_STATEBLOCK;

typedef struct {
    D3DKMT_HANDLE hAllocation;
    UINT          width;
    UINT          height;
    UINT          pitch;
    UINT          byte_size;
    VOID         *sys_ptr;       /* Runtime preallocated pSysMem or private UMD heap buffer */
    VOID         *app_ptr;       /* Active pointer when app_locked != 0 */
    UINT          app_locked;
    BOOLEAN       has_km_alloc;
    BOOLEAN       owns_sys_ptr;
} G7_SUBRES;

struct G7_RESOURCE_S {
    UINT                 magic;
    G7_RESOURCE         *next;
    HANDLE               hRTResource;
    D3DKMT_HANDLE        hKMResource;
    D3DDDIFORMAT         format;
    D3DDDI_POOL          pool;
    D3DDDI_RESOURCEFLAGS flags;
    UINT                 mip_levels;
    UINT                 surf_count;
    BOOLEAN              has_km_alloc;
    BOOLEAN              opened_shared;
    BOOLEAN              is_linear_buffer;
    BOOLEAN              is_depth_stencil;
    G7_SUBRES            subs[G7_MAX_SUBRESOURCES];
};

typedef struct {
    UINT   stream;
    UINT   offset;
    UCHAR  type;
    UCHAR  usage;
    UCHAR  usage_index;
    UCHAR  pad;
} G7_VDECL_ELEM;

struct G7_VDECL_S {
    UINT          magic;
    G7_VDECL     *next;
    UINT          count;
    G7_VDECL_ELEM elems[G7_MAX_VDECL_ELEMENTS];
};

struct G7_QUERY_S {
    UINT            magic;
    G7_QUERY       *next;
    D3DDDIQUERYTYPE type;
    BOOLEAN         signaled;
};

typedef struct {
    G7_RESOURCE *vb;
    const VOID  *um_ptr;
    UINT         offset;
    UINT         stride;
    UINT         freq;
    BOOLEAN      is_um;
} G7_STREAM_STATE;

typedef struct {
    G7_RESOURCE *ib;
    const VOID  *um_ptr;
    UINT         stride;
    BOOLEAN      is_um;
} G7_INDEX_STATE;

typedef struct G7_PIXEL_SHADER {
    struct G7_PIXEL_SHADER *next;
    UINT words;
    UINT code[];
} G7_PIXEL_SHADER;

#ifdef G7_LAB_PS20
#define G7_VS_OUT_POS         (1u << 0u)
#define G7_VS_OUT_COLOR0      (1u << 1u)
#define G7_VS_OUT_TEX0        (1u << 2u)
#define G7_VS_OUT_TEX1        (1u << 3u)
#define G7_VS_OUT_FOG         (1u << 4u)

typedef struct {
    UCHAR   usage;
    UCHAR   usage_index;
    UCHAR   write_mask;
    BOOLEAN present;
} G7_VS_DCL;

typedef struct {
    UINT  reg;
    FLOAT val[4];
} G7_VS_DEF;

typedef struct G7_VERTEX_SHADER {
    UINT                     magic;
    struct G7_VERTEX_SHADER *next;
    UINT                     words;
    UINT                     dcl_mask;
    UINT                     def_count;
    UINT                     output_mask;
    G7_VS_DCL                dcls[G7_MAX_VS_INPUTS];
    G7_VS_DEF                defs[G7_MAX_VS_DEFS];
    UINT                     code[];
} G7_VERTEX_SHADER;
#endif

typedef struct {
    G7_PIXEL_SHADER *ps;
    FLOAT            ps_constants[32][4];
#ifdef G7_LAB_PS20
    G7_VERTEX_SHADER     *vs;
    FLOAT                 vs_constants[G7_MAX_VS_CONSTS][4];
    BOOL                  vs_bool[16];
    D3DMATRIX             world;
    D3DMATRIX             view;
    D3DMATRIX             proj;
    D3DDDIARG_SETMATERIAL material;
#endif
    UINT             rs[G7_MAX_RENDER_STATES];
    UINT             tss[G7_MAX_TEX_STAGES][G7_MAX_TSS_STATES];
    G7_RESOURCE     *textures[G7_MAX_TEX_STAGES];
    D3DDDIARG_VIEWPORTINFO viewport;
    FLOAT            min_z;
    FLOAT            max_z;
    RECT             scissor;
    BOOLEAN          has_viewport;
    BOOLEAN          has_scissor;
    G7_VDECL        *vdecl;
    UINT             fvf;
    BOOLEAN          use_fvf;
    G7_STREAM_STATE  streams[G7_MAX_STREAMS];
    G7_INDEX_STATE   indices;
} G7_PIPELINE_STATE;

struct G7_STATEBLOCK_S {
    UINT              magic;
    G7_STATEBLOCK    *next;
    D3DSTATEBLOCKTYPE type;
    G7_PIPELINE_STATE state;
};

struct G7_ADAPTER_S {
    UINT                   magic;
    HANDLE                 hRTAdapter;
    UINT                   interface_ver;
    UINT                   runtime_ver;
    D3DDDI_ADAPTERCALLBACKS cb;
};

struct G7_DEVICE_S {
    UINT                  magic;
    G7_ADAPTER           *adapter;
    HANDLE                hRTDevice;
    D3DDDI_DEVICECALLBACKS cb;
    HANDLE                hContext;
    BOOLEAN               in_scene;
    BOOLEAN               recording_sb;
    G7_STATEBLOCK        *active_sb;

    G7_RESOURCE          *rt0;
    UINT                  rt0_sub;
    G7_RESOURCE          *ds;
    UINT                  ds_sub;
    G7_PIPELINE_STATE     state;

    G7_RESOURCE          *resources;
    G7_VDECL             *vdecls;
    G7_PIXEL_SHADER      *shaders;
#ifdef G7_LAB_PS20
    G7_VERTEX_SHADER     *vshaders;
#endif
    G7_QUERY             *queries;
    G7_STATEBLOCK        *stateblocks;
};

/* Freestanding memory and heap primitives implemented in umd.c. */
static VOID *umd_alloc(SIZE_T bytes);
static VOID  umd_free(VOID *ptr);
static VOID  umd_zero(VOID *dst, SIZE_T bytes);
static VOID  umd_copy(VOID *dst, const VOID *src, SIZE_T bytes);
static VOID  umd_move(VOID *dst, const VOID *src, SIZE_T bytes);

static BOOLEAN umd_valid_kmd_surface(const G7_KMD_SURFACE *s) {
    if (!s || s->type < G7_KMD_STDALLOC_SHAREDPRIMARY || s->type > G7_KMD_STDALLOC_GDI)
        return FALSE;
    if (!s->width || s->width > G7_KMD_MAX_DIM || !s->height || s->height > G7_KMD_MAX_DIM)
        return FALSE;
    if (s->format != D3DDDIFMT_X8R8G8B8 && s->format != D3DDDIFMT_A8R8G8B8)
        return FALSE;
    if (s->pitch != s->width * 4u)
        return FALSE;
    return ((UINT64)s->height * (UINT64)s->pitch) <= (UINT64)G7_KMD_MAX_SURFACE_BYTES;
}

static BOOLEAN umd_is_color32_format(D3DDDIFORMAT fmt) {
    return fmt == D3DDDIFMT_X8R8G8B8 || fmt == D3DDDIFMT_A8R8G8B8;
}

#ifdef G7_LAB_PS20
static BOOLEAN umd_is_depth_format(D3DDDIFORMAT fmt) {
    return fmt == D3DDDIFMT_D24S8 ||
           fmt == D3DDDIFMT_D24X8 ||
           fmt == D3DDDIFMT_D16 ||
           fmt == D3DDDIFMT_D16_LOCKABLE;
}

static UINT umd_depth_bpp(D3DDDIFORMAT fmt) {
    if (fmt == D3DDDIFMT_D16 || fmt == D3DDDIFMT_D16_LOCKABLE)
        return 2u;
    if (fmt == D3DDDIFMT_D24S8 || fmt == D3DDDIFMT_D24X8)
        return 4u;
    return 0u;
}

static BOOLEAN umd_depth_has_stencil(D3DDDIFORMAT fmt) {
    return fmt == D3DDDIFMT_D24S8 ? TRUE : FALSE;
}
#endif

static G7_DEVICE *umd_get_device(HANDLE hDevice) {
    G7_DEVICE *dev = (G7_DEVICE *)hDevice;
    if (!dev || dev->magic != G7_MAGIC_DEVICE)
        return NULL;
    return dev;
}

static G7_ADAPTER *umd_get_adapter(HANDLE hAdapter) {
    G7_ADAPTER *ad = (G7_ADAPTER *)hAdapter;
    if (!ad || ad->magic != G7_MAGIC_ADAPTER)
        return NULL;
    return ad;
}

static G7_RESOURCE *umd_find_resource(G7_DEVICE *dev, HANDLE hRes) {
    if (!dev || !hRes)
        return NULL;
    for (G7_RESOURCE *r = dev->resources; r; r = r->next) {
        if ((HANDLE)r == hRes && r->magic == G7_MAGIC_RESOURCE)
            return r;
    }
    return NULL;
}

static G7_VDECL *umd_find_vdecl(G7_DEVICE *dev, HANDLE hDecl) {
    if (!dev || !hDecl)
        return NULL;
    for (G7_VDECL *v = dev->vdecls; v; v = v->next) {
        if ((HANDLE)v == hDecl && v->magic == G7_MAGIC_VDECL)
            return v;
    }
    return NULL;
}

static G7_QUERY *umd_find_query(G7_DEVICE *dev, HANDLE hQuery) {
    if (!dev || !hQuery)
        return NULL;
    for (G7_QUERY *q = dev->queries; q; q = q->next) {
        if ((HANDLE)q == hQuery && q->magic == G7_MAGIC_QUERY)
            return q;
    }
    return NULL;
}

static G7_STATEBLOCK *umd_find_stateblock(G7_DEVICE *dev, HANDLE hSb) {
    if (!dev || !hSb)
        return NULL;
    for (G7_STATEBLOCK *sb = dev->stateblocks; sb; sb = sb->next) {
        if ((HANDLE)sb == hSb && sb->magic == G7_MAGIC_STATEBLOCK)
            return sb;
    }
    return NULL;
}

#ifdef G7_LAB_PS20
static G7_VERTEX_SHADER *umd_find_vshader(G7_DEVICE *dev, HANDLE hShader) {
    if (!dev || !hShader)
        return NULL;
    for (G7_VERTEX_SHADER *vs = dev->vshaders; vs; vs = vs->next) {
        if ((HANDLE)vs == hShader && vs->magic == G7_MAGIC_VSHADER)
            return vs;
    }
    return NULL;
}
#endif

#endif /* G7_UMD_KMD_H */
