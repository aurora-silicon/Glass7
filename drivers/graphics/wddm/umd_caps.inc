/* Honest WDDM 1.1 D3D9 / D3D9Ex capability reporting for Glass7 UMD. */

#ifdef G7_LAB_PS20
static const FORMATOP g7_umd_formats[19] = {
#else
static const FORMATOP g7_umd_formats[2] = {
#endif
    {
        /* Display mode format: opaque 32-bit X8R8G8B8 only carries DISPLAYMODE + 3DACCELERATION. */
        .Format = D3DDDIFMT_X8R8G8B8,
        .Operations = FORMATOP_DISPLAYMODE |
                      FORMATOP_3DACCELERATION |
                      FORMATOP_SAME_FORMAT_RENDERTARGET |
                      FORMATOP_OFFSCREEN_RENDERTARGET |
                      FORMATOP_OFFSCREENPLAIN |
                      FORMATOP_TEXTURE |
#ifdef G7_LAB_PS20
                      FORMATOP_VOLUMETEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD |
                      FORMATOP_SRGBWRITE |
#endif
                      FORMATOP_CONVERT_TO_ARGB |
                      FORMATOP_MEMBEROFGROUP_ARGB,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* Alpha format: never set FORMATOP_DISPLAYMODE or FORMATOP_3DACCELERATION here. */
        .Format = D3DDDIFMT_A8R8G8B8,
        .Operations = FORMATOP_SAME_FORMAT_RENDERTARGET |
                      FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET |
                      FORMATOP_OFFSCREEN_RENDERTARGET |
                      FORMATOP_OFFSCREENPLAIN |
                      FORMATOP_TEXTURE |
#ifdef G7_LAB_PS20
                      FORMATOP_VOLUMETEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD |
                      FORMATOP_SRGBWRITE |
#endif
                      FORMATOP_CONVERT_TO_ARGB |
                      FORMATOP_MEMBEROFGROUP_ARGB,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
#ifdef G7_LAB_PS20
    {
        /* 16-bit RGB565 (required by Win8/8.1 d3d10level9.dll for B5G6R5_UNORM FL 9_1). */
        .Format = D3DDDIFMT_R5G6B5,
        .Operations = FORMATOP_SAME_FORMAT_RENDERTARGET |
                      FORMATOP_OFFSCREEN_RENDERTARGET |
                      FORMATOP_OFFSCREENPLAIN |
                      FORMATOP_TEXTURE |
                      FORMATOP_VOLUMETEXTURE |
                      FORMATOP_CUBETEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 16-bit A1R5G5B5 (required by Win8/8.1 d3d10level9.dll for B5G5R5A1_UNORM FL 9_1). */
        .Format = D3DDDIFMT_A1R5G5B5,
        .Operations = FORMATOP_OFFSCREENPLAIN |
                      FORMATOP_TEXTURE |
                      FORMATOP_VOLUMETEXTURE |
                      FORMATOP_CUBETEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 16-bit A4R4G4B4 (required by Win8/8.1 d3d10level9.dll for B4G4R4A4_UNORM FL 9_1). */
        .Format = D3DDDIFMT_A4R4G4B4,
        .Operations = FORMATOP_OFFSCREENPLAIN |
                      FORMATOP_TEXTURE |
                      FORMATOP_VOLUMETEXTURE |
                      FORMATOP_CUBETEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 8-bit luminance (maps to DXGI_FORMAT_R8_UNORM in 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_L8,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_VOLUMETEXTURE |
                      FORMATOP_CUBETEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 8-bit alpha (maps to DXGI_FORMAT_A8_UNORM in 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_A8,
        .Operations = FORMATOP_TEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* Signed 8x2 normal/bump (maps to DXGI_FORMAT_R8G8_SNORM in 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_V8U8,
        .Operations = FORMATOP_TEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* Signed 8x4 (maps to DXGI_FORMAT_R8G8B8A8_SNORM in 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_Q8W8V8U8,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_CUBETEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* Signed 16x2 (maps to DXGI_FORMAT_R16G16_SNORM in 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_V16U16,
        .Operations = FORMATOP_TEXTURE,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* BC1 / DXT1 compressed texture (BC1_UNORM & BC1_UNORM_SRGB). */
        .Format = D3DDDIFMT_DXT1,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* DXT2 (required by Win7 SP1 d3d10level9.dll for BC2_UNORM & BC2_UNORM_SRGB). */
        .Format = D3DDDIFMT_DXT2,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* DXT3 compressed texture. */
        .Format = D3DDDIFMT_DXT3,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* DXT4 (required by Win7 SP1 d3d10level9.dll for BC3_UNORM & BC3_UNORM_SRGB). */
        .Format = D3DDDIFMT_DXT4,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* DXT5 compressed texture. */
        .Format = D3DDDIFMT_DXT5,
        .Operations = FORMATOP_TEXTURE |
                      FORMATOP_CUBETEXTURE |
                      FORMATOP_SRGBREAD,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 24-bit depth + 8-bit stencil (required for 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_D24S8,
        .Operations = FORMATOP_ZSTENCIL |
                      FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 24-bit depth without stencil. */
        .Format = D3DDDIFMT_D24X8,
        .Operations = FORMATOP_ZSTENCIL |
                      FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* 16-bit depth without stencil (required for 10Level9 FL 9_1). */
        .Format = D3DDDIFMT_D16,
        .Operations = FORMATOP_ZSTENCIL |
                      FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
    {
        /* Lockable 16-bit depth without stencil. */
        .Format = D3DDDIFMT_D16_LOCKABLE,
        .Operations = FORMATOP_ZSTENCIL |
                      FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH,
        .FlipMsTypes = 0u,
        .BltMsTypes = 0u,
        .PrivateFormatBitCount = 0u,
    },
#endif
};

static const D3DDDIQUERYTYPE g7_umd_queries[1] = {
    D3DDDIQUERYTYPE_EVENT,
};

static void g7_umd_fill_d3d9_caps(D3DCAPS9 *c, const G7_ADAPTER *ad) {
    (void)ad;
    umd_zero(c, sizeof(*c));

    c->DeviceType = D3DDEVTYPE_HAL;
    c->AdapterOrdinal = 0u;

    /* Vista SP2 and Win7 SP1 d3d9.dll test (Caps & DDCAPS_BLT) during adapter
       enumeration; omitting DDCAPS_BLT (0x00000040) marks the adapter as lacking
       DDraw/primary support, skips primary surface creation in CSwapChain::Init
       and CDriverSurface, and crashes Vista Dwm.exe at D3D9SetDisplayModeLH
       (d3d9.dll+0x202f4) on a NULL primary handle. IDirect3D9::GetDeviceCaps
       masks Caps with 0x02020000 before returning to apps, so apps still see only
       D3DCAPS_READ_SCANLINE. G7UmdBlt genuinely implements color-fill/copy/stretch blts. */
#define G7_DDCAPS_BLT 0x00000040u
#ifdef G7_LAB_PS20
    /* KMD implements G7GetScanLine via 60 Hz QPC cadence in the lab profile. */
    c->Caps = G7_DDCAPS_BLT | D3DCAPS_READ_SCANLINE;
#else
    /* No hardware overlays or scanline readback in current miniport. */
    c->Caps = G7_DDCAPS_BLT;
#endif
    /* Win7 requires DYNAMICTEXTURES for a DX9 driver. Lock/Unlock
       maps the allocation synchronously, including dynamic color textures. */
    c->Caps2 = D3DCAPS2_CANSHARERESOURCE | D3DCAPS2_DYNAMICTEXTURES;
    c->Caps3 = D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_IMMEDIATE;
    c->CursorCaps = 0u;

    /* Baseline D3D9 HAL. The PS20 lab profile extends these caps below. */
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY |
                 D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                 D3DDEVCAPS_TEXTURESYSTEMMEMORY |
                 D3DDEVCAPS_TEXTUREVIDEOMEMORY |
                 D3DDEVCAPS_DRAWPRIMTLVERTEX |
                 D3DDEVCAPS_DRAWPRIMITIVES2 |
                 D3DDEVCAPS_DRAWPRIMITIVES2EX |
                 D3DDEVCAPS_HWRASTERIZATION |
                 D3DDEVCAPS_CANRENDERAFTERFLIP;

    c->PrimitiveMiscCaps = D3DPMISCCAPS_CULLNONE |
                           D3DPMISCCAPS_CULLCW |
                           D3DPMISCCAPS_CULLCCW |
                           D3DPMISCCAPS_COLORWRITEENABLE |
                           D3DPMISCCAPS_BLENDOP |
                           D3DPMISCCAPS_PERSTAGECONSTANT;

    c->RasterCaps = D3DPRASTERCAPS_SCISSORTEST;
    c->ZCmpCaps = 0u;

    c->SrcBlendCaps = D3DPBLENDCAPS_ZERO |
                      D3DPBLENDCAPS_ONE |
                      D3DPBLENDCAPS_SRCCOLOR |
                      D3DPBLENDCAPS_INVSRCCOLOR |
                      D3DPBLENDCAPS_SRCALPHA |
                      D3DPBLENDCAPS_INVSRCALPHA |
                      D3DPBLENDCAPS_DESTALPHA |
                      D3DPBLENDCAPS_INVDESTALPHA |
                      D3DPBLENDCAPS_DESTCOLOR |
                      D3DPBLENDCAPS_INVDESTCOLOR;
    c->DestBlendCaps = c->SrcBlendCaps;

    c->AlphaCmpCaps = D3DPCMPCAPS_NEVER |
                      D3DPCMPCAPS_LESS |
                      D3DPCMPCAPS_EQUAL |
                      D3DPCMPCAPS_LESSEQUAL |
                      D3DPCMPCAPS_GREATER |
                      D3DPCMPCAPS_NOTEQUAL |
                      D3DPCMPCAPS_GREATEREQUAL |
                      D3DPCMPCAPS_ALWAYS;

    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB |
                   D3DPSHADECAPS_ALPHAGOURAUDBLEND;

    c->TextureCaps = D3DPTEXTURECAPS_ALPHA |
                     D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE;
    c->TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT |
                           D3DPTFILTERCAPS_MAGFPOINT;
    c->CubeTextureFilterCaps = 0u;
    c->VolumeTextureFilterCaps = 0u;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP |
                            D3DPTADDRESSCAPS_MIRROR |
                            D3DPTADDRESSCAPS_CLAMP |
                            D3DPTADDRESSCAPS_BORDER |
                            D3DPTADDRESSCAPS_INDEPENDENTUV;
    c->VolumeTextureAddressCaps = 0u;
    c->LineCaps = D3DLINECAPS_TEXTURE |
                  D3DLINECAPS_BLEND |
                  D3DLINECAPS_ALPHACMP;

    /* 2048x2048x4 = 16 MiB, matching G7CreateAllocation's 16 MiB surface limit. */
    c->MaxTextureWidth = G7_KMD_MAX_TEX_DIM;
    c->MaxTextureHeight = G7_KMD_MAX_TEX_DIM;
    c->MaxVolumeExtent = 0u;
    c->MaxTextureRepeat = 2048u;
    c->MaxTextureAspectRatio = 0u;
    c->MaxAnisotropy = 1u;
    c->MaxVertexW = 1e10f;

    c->GuardBandLeft = 0.0f;
    c->GuardBandTop = 0.0f;
    c->GuardBandRight = 0.0f;
    c->GuardBandBottom = 0.0f;
    c->ExtentsAdjust = 0.0f;
    c->StencilCaps = 0u;

    c->FVFCaps = 1u | D3DFVFCAPS_DONOTSTRIPELEMENTS;
    c->TextureOpCaps = D3DTEXOPCAPS_DISABLE |
                       D3DTEXOPCAPS_SELECTARG1 |
                       D3DTEXOPCAPS_SELECTARG2 |
                       D3DTEXOPCAPS_MODULATE |
                       D3DTEXOPCAPS_MODULATE2X |
                       D3DTEXOPCAPS_MODULATE4X |
                       D3DTEXOPCAPS_ADD |
                       D3DTEXOPCAPS_ADDSIGNED |
                       D3DTEXOPCAPS_SUBTRACT;
    c->MaxTextureBlendStages = 1u;
    c->MaxSimultaneousTextures = 1u;

    c->VertexProcessingCaps = 0u;
    c->MaxActiveLights = 0u;
    c->MaxUserClipPlanes = 0u;
    c->MaxVertexBlendMatrices = 0u;
    c->MaxVertexBlendMatrixIndex = 0u;
    c->MaxPointSize = 1.0f;

    c->MaxPrimitiveCount = 65535u;
    c->MaxVertexIndex = 65535u;
    c->MaxStreams = G7_MAX_STREAMS;
    c->MaxStreamStride = 256u;

    /* The regular build relies on Windows software vertex processing. */
    c->VertexShaderVersion = D3DVS_VERSION(0u, 0u);
    c->MaxVertexShaderConst = 0u;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT;
#ifdef G7_LAB_PS20
    /* The PS20 profile compiles vs_2_0 and ps_2_0 to typed instructions.
       It rejects unsupported programs when creating the shader. Hardware
       vertex processing is enabled for bounded transformed draws (vs_2_0
       and unlit fixed-function world/view/projection) without claiming
       PUREDEVICE, fixed-function lighting, user clip planes, vertex blending,
       nested or dynamic flow control, relative addressing, W-buffer, or
       vertex textures. Linear, mipmapped, and 2x anisotropic minification
       filtering are implemented across all 8 stages/samplers for FL 9_1 2D,
       cube, and volume textures (XRGB/ARGB, L8, A8, V8U8, Q8W8V8U8, V16U16,
       DXT1..5) with sRGB read/write; bilinear StretchRect/Blt filtering,
       Gouraud-interpolated vertex fog and specular color, fullscreen gamma
       ramp, depth/stencil testing (D24S8/D24X8/D16/D16_LOCKABLE), depth bias,
       two-sided stencil, perspective-correct interpolation, separate alpha
       blend, and blend factor are genuinely implemented in software. */
    c->Caps2 |= D3DCAPS2_FULLSCREENGAMMA;
    c->DevCaps |= D3DDEVCAPS_HWTRANSFORMANDLIGHT;
    c->FVFCaps = G7_MAX_TEX_STAGES | D3DFVFCAPS_DONOTSTRIPELEMENTS;
    c->VertexShaderVersion = D3DVS_VERSION(2u, 0u);
    c->MaxVertexShaderConst = G7_MAX_VS_CONSTS;
    c->VS20Caps.Caps = 0u;
    c->VS20Caps.DynamicFlowControlDepth = D3DVS20_MIN_DYNAMICFLOWCONTROLDEPTH;
    c->VS20Caps.NumTemps = D3DVS20_MIN_NUMTEMPS;
    c->VS20Caps.StaticFlowControlDepth = D3DVS20_MIN_STATICFLOWCONTROLDEPTH;
    c->MaxVShaderInstructionsExecuted = 256u;
    c->PrimitiveMiscCaps |= G7_D3DPMISCCAPS_FOGINFVF |
                            D3DPMISCCAPS_MASKZ |
                            D3DPMISCCAPS_SEPARATEALPHABLEND;
    c->RasterCaps |= D3DPRASTERCAPS_ZTEST |
                     D3DPRASTERCAPS_DEPTHBIAS |
                     D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS |
                     D3DPRASTERCAPS_COLORPERSPECTIVE |
                     D3DPRASTERCAPS_MIPMAPLODBIAS;
    c->ShadeCaps |= D3DPSHADECAPS_FOGGOURAUD |
                    D3DPSHADECAPS_SPECULARGOURAUDRGB;
    c->ZCmpCaps = D3DPCMPCAPS_NEVER |
                  D3DPCMPCAPS_LESS |
                  D3DPCMPCAPS_EQUAL |
                  D3DPCMPCAPS_LESSEQUAL |
                  D3DPCMPCAPS_GREATER |
                  D3DPCMPCAPS_NOTEQUAL |
                  D3DPCMPCAPS_GREATEREQUAL |
                  D3DPCMPCAPS_ALWAYS;
    c->StencilCaps = D3DSTENCILCAPS_KEEP |
                     D3DSTENCILCAPS_ZERO |
                     D3DSTENCILCAPS_REPLACE |
                     D3DSTENCILCAPS_INCRSAT |
                     D3DSTENCILCAPS_DECRSAT |
                     D3DSTENCILCAPS_INVERT |
                     D3DSTENCILCAPS_INCR |
                     D3DSTENCILCAPS_DECR |
                     D3DSTENCILCAPS_TWOSIDED;
    c->LineCaps |= D3DLINECAPS_ZTEST |
                   D3DLINECAPS_FOG;
    c->SrcBlendCaps |= D3DPBLENDCAPS_SRCALPHASAT |
                       D3DPBLENDCAPS_BLENDFACTOR;
    c->DestBlendCaps = c->SrcBlendCaps;
    /* Keep POW2 and NONPOW2CONDITIONAL both clear for full NPOT support. */
    c->TextureCaps |= D3DPTEXTURECAPS_PERSPECTIVE |
                      D3DPTEXTURECAPS_MIPMAP |
                      D3DPTEXTURECAPS_CUBEMAP |
                      D3DPTEXTURECAPS_MIPCUBEMAP |
                      D3DPTEXTURECAPS_VOLUMEMAP |
                      D3DPTEXTURECAPS_MIPVOLUMEMAP;
    c->MaxAnisotropy = 2u;
    c->RasterCaps |= D3DPRASTERCAPS_ANISOTROPY;
    c->TextureFilterCaps |= D3DPTFILTERCAPS_MINFANISOTROPIC |
                            D3DPTFILTERCAPS_MINFLINEAR |
                            D3DPTFILTERCAPS_MAGFLINEAR |
                            D3DPTFILTERCAPS_MIPFPOINT |
                            D3DPTFILTERCAPS_MIPFLINEAR;
    c->CubeTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT |
                               D3DPTFILTERCAPS_MINFLINEAR |
                               D3DPTFILTERCAPS_MAGFPOINT |
                               D3DPTFILTERCAPS_MAGFLINEAR |
                               D3DPTFILTERCAPS_MIPFPOINT |
                               D3DPTFILTERCAPS_MIPFLINEAR;
    c->VolumeTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT |
                                 D3DPTFILTERCAPS_MINFLINEAR |
                                 D3DPTFILTERCAPS_MAGFPOINT |
                                 D3DPTFILTERCAPS_MAGFLINEAR |
                                 D3DPTFILTERCAPS_MIPFPOINT |
                                 D3DPTFILTERCAPS_MIPFLINEAR;
    c->VolumeTextureAddressCaps = D3DPTADDRESSCAPS_WRAP |
                                  D3DPTADDRESSCAPS_MIRROR |
                                  D3DPTADDRESSCAPS_CLAMP |
                                  D3DPTADDRESSCAPS_BORDER |
                                  D3DPTADDRESSCAPS_INDEPENDENTUV;
    c->MaxVolumeExtent = G7_MAX_VOLUME_EXTENT;
    c->StretchRectFilterCaps |= D3DPTFILTERCAPS_MINFLINEAR |
                                D3DPTFILTERCAPS_MAGFLINEAR;
    c->PixelShaderVersion = D3DPS_VERSION(2u, 0u);
    c->PixelShader1xMaxValue = 8.0f;
    c->PS20Caps.NumTemps = D3DPS20_MIN_NUMTEMPS;
    c->PS20Caps.NumInstructionSlots = D3DPS20_MIN_NUMINSTRUCTIONSLOTS;
    c->MaxPShaderInstructionsExecuted = 256u;
    c->MaxTextureBlendStages = G7_MAX_TEX_STAGES;
    c->MaxSimultaneousTextures = G7_MAX_TEX_STAGES;
#else
    c->PixelShaderVersion = D3DPS_VERSION(0u, 0u);
#endif

    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET |
                  D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET |
                  D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES;

    c->MaxNpatchTessellationLevel = 0.0f;
    c->MasterAdapterOrdinal = 0u;
    c->AdapterOrdinalInGroup = 0u;
    c->NumberOfAdaptersInGroup = 1u;
#ifdef G7_LAB_PS20
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N;
#ifdef G7_ENABLE_SM3_CAPS
    if (ad && (ad->render3d_caps & G7_3D_CAP_SM3_DYNAMIC) != 0u)
        umd_r3d_apply_sm3_caps(c, ad->render3d_caps);
#endif
#endif
    c->NumSimultaneousRTs = 1u;
}

static HRESULT APIENTRY G7UmdGetCaps(HANDLE hAdapter, CONST D3DDDIARG_GETCAPS *pData) {
    G7_ADAPTER *ad = umd_get_adapter(hAdapter);
    if (!ad || !pData)
        return E_INVALIDARG;

    switch (pData->Type) {
    case D3DDDICAPS_DDRAW: {
        if (!pData->pData || pData->DataSize < sizeof(DDRAW_CAPS))
            return E_INVALIDARG;
        DDRAW_CAPS *dc = (DDRAW_CAPS *)pData->pData;
        umd_zero(dc, sizeof(*dc));
        dc->Caps = DDRAW_CAPS_COLORKEY;
        dc->Caps2 = DDRAW_CAPS2_FLIPINTERVAL | DDRAW_CAPS2_FLIPNOVSYNC;
        dc->CKeyCaps = DDRAW_CKEYCAPS_SRCBLT;
        dc->FxCaps = DDRAW_FXCAPS_BLTMIRRORLEFTRIGHT | DDRAW_FXCAPS_BLTMIRRORUPDOWN;
        dc->MaxVideoPorts = 0u;
        return S_OK;
    }

    case D3DDDICAPS_DDRAW_MODE_SPECIFIC: {
        if (!pData->pData || pData->DataSize < sizeof(DDRAW_MODE_SPECIFIC_CAPS))
            return E_INVALIDARG;
        DDRAW_MODE_SPECIFIC_CAPS *mc = (DDRAW_MODE_SPECIFIC_CAPS *)pData->pData;
        UINT head = mc->Head;
        umd_zero(mc, sizeof(*mc));
        mc->Head = head;
        return S_OK;
    }

    case D3DDDICAPS_GETFORMATCOUNT: {
        if (!pData->pData || pData->DataSize < sizeof(UINT))
            return E_INVALIDARG;
        *(UINT *)pData->pData = (UINT)(sizeof(g7_umd_formats) / sizeof(g7_umd_formats[0]));
        return S_OK;
    }

    case D3DDDICAPS_GETFORMATDATA: {
        if (!pData->pData || pData->DataSize < sizeof(g7_umd_formats))
            return E_INVALIDARG;
        umd_copy(pData->pData, g7_umd_formats, sizeof(g7_umd_formats));
        return S_OK;
    }

    case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS: {
        if (!pData->pData || pData->DataSize < sizeof(DDIMULTISAMPLEQUALITYLEVELSDATA))
            return E_INVALIDARG;
        DDIMULTISAMPLEQUALITYLEVELSDATA *ms = (DDIMULTISAMPLEQUALITYLEVELSDATA *)pData->pData;
        if (ms->MsType == D3DDDIMULTISAMPLE_NONE &&
            (umd_is_color32_format(ms->Format)
#ifdef G7_LAB_PS20
             || umd_is_depth_format(ms->Format)
             || umd_is_fl91_tex_format(ms->Format)
#endif
            )) {
            ms->QualityLevels = 1u;
            return S_OK;
        }
        ms->QualityLevels = 0u;
        return S_OK;
    }

    case D3DDDICAPS_GETD3DQUERYCOUNT: {
        if (!pData->pData || pData->DataSize < sizeof(UINT))
            return E_INVALIDARG;
        *(UINT *)pData->pData = (UINT)(sizeof(g7_umd_queries) / sizeof(g7_umd_queries[0]));
        return S_OK;
    }

    case D3DDDICAPS_GETD3DQUERYDATA: {
        if (!pData->pData || pData->DataSize < sizeof(g7_umd_queries))
            return E_INVALIDARG;
        umd_copy(pData->pData, g7_umd_queries, sizeof(g7_umd_queries));
        return S_OK;
    }

    case D3DDDICAPS_GETD3D9CAPS: {
        if (!pData->pData || pData->DataSize < sizeof(D3DCAPS9))
            return E_INVALIDARG;
        g7_umd_fill_d3d9_caps((D3DCAPS9 *)pData->pData, ad);
        return S_OK;
    }

    case D3DDDICAPS_GETGAMMARAMPCAPS: {
        if (!pData->pData || pData->DataSize < sizeof(DDIGAMMACAPS))
            return E_INVALIDARG;
#ifdef G7_LAB_PS20
        ((DDIGAMMACAPS *)pData->pData)->GammaCaps = GAMMA_CAP_RGB256x3x16;
#else
        ((DDIGAMMACAPS *)pData->pData)->GammaCaps = 0u;
#endif
        return S_OK;
    }

    case D3DDDICAPS_GETDECODEGUIDCOUNT:
    case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT:
    case D3DDDICAPS_GETEXTENSIONGUIDCOUNT: {
        if (!pData->pData || pData->DataSize < sizeof(UINT))
            return E_INVALIDARG;
        *(UINT *)pData->pData = 0u;
        return S_OK;
    }

    default:
        return D3DDDIERR_NOTAVAILABLE;
    }
}
