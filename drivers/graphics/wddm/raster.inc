/* Bounded, integer-only Win7 WDDM 1.1 GDI DDI software pixel rasterizer.
 * Pixels (src, dst) and surface colors are 32-bit little-endian BGRA
 * (B=[7:0], G=[15:8], R=[23:16], A=[31:24]).
 * Validates only opcode, ROP, and mode/flag fields; command framing,
 * allocation traversal, addressing, and clipping are owned by the caller.
 */

static BOOLEAN g7_raster_bitblt_rop3_ok(WORD rop3) {
    /* BitBlt carries (S, D) with no pattern P: valid ROP3 is 8-bit and
     * independent of P (high nibble P=1 equals low nibble P=0). */
    UINT r = (UINT)rop3;
    return r <= 0xFFu && (((r >> 4) & 0x0Fu) == (r & 0x0Fu));
}

static BOOLEAN g7_raster_colorfill_rop3_ok(WORD rop3) {
    /* ColorFill carries (P, D) with no source S: valid ROP3 is 8-bit and
     * independent of S (bits [7,6,3,2] for S=1 equal bits [5,4,1,0] for S=0). */
    UINT r = (UINT)rop3;
    return r <= 0xFFu && (((r >> 2) & 0x33u) == (r & 0x33u));
}

static ULONG g7_raster_rop2(UINT nibble, ULONG a, ULONG b) {
    ULONG out = 0;
    if (nibble & 8u)
        out |= a & b;
    if (nibble & 4u)
        out |= a & ~b;
    if (nibble & 2u)
        out |= ~a & b;
    if (nibble & 1u)
        out |= ~a & ~b;
    return out;
}

static ULONG g7_raster_blend_ch(UINT sc, UINT dc, UINT sca255, UINT inv_num) {
    UINT v = (sc * sca255 + dc * inv_num + 32512u) / 65025u;
    return v > 255u ? 255u : (ULONG)v;
}

static ULONG g7_raster_alphablend(const DXGK_GDIARG_ALPHABLEND *ab, ULONG src, ULONG dst) {
    UINT sca = (UINT)ab->SourceConstantAlpha;
    UINT sa = ab->SourceHasAlpha ? (UINT)((src >> 24) & 0xFFu) : 255u;
    UINT sca255 = sca * 255u;
    UINT inv_num = 65025u - sa * sca;
    ULONG b = g7_raster_blend_ch((UINT)(src & 0xFFu), (UINT)(dst & 0xFFu), sca255, inv_num);
    ULONG g =
        g7_raster_blend_ch((UINT)((src >> 8) & 0xFFu), (UINT)((dst >> 8) & 0xFFu), sca255, inv_num);
    ULONG r = g7_raster_blend_ch((UINT)((src >> 16) & 0xFFu), (UINT)((dst >> 16) & 0xFFu), sca255,
                                 inv_num);
    ULONG a = g7_raster_blend_ch(sa, (UINT)((dst >> 24) & 0xFFu), sca255, inv_num);
    return b | (g << 8) | (r << 16) | (a << 24);
}

static BOOLEAN g7_raster_supported(const DXGK_RENDERKM_COMMAND *cmd) {
    if (!cmd)
        return FALSE;
    switch (cmd->OpCode) {
    case DXGK_GDIOP_BITBLT:
        switch (cmd->Command.BitBlt.Rop) {
        case DXGK_GDIROP_SRCCOPY:
        case DXGK_GDIROP_SRCINVERT:
        case DXGK_GDIROP_SRCAND:
        case DXGK_GDIROP_SRCOR:
            return TRUE;
        case DXGK_GDIROP_ROP3:
            return g7_raster_bitblt_rop3_ok(cmd->Command.BitBlt.Rop3);
        default:
            return FALSE;
        }
    case DXGK_GDIOP_COLORFILL:
        switch (cmd->Command.ColorFill.Rop) {
        case DXGK_GDIROPCF_PATCOPY:
        case DXGK_GDIROPCF_PATINVERT:
        case DXGK_GDIROPCF_PDXN:
        case DXGK_GDIROPCF_DSTINVERT:
        case DXGK_GDIROPCF_PATAND:
        case DXGK_GDIROPCF_PATOR:
            return TRUE;
        case DXGK_GDIROPCF_ROP3:
            return g7_raster_colorfill_rop3_ok(cmd->Command.ColorFill.Rop3);
        default:
            return FALSE;
        }
    case DXGK_GDIOP_ALPHABLEND:
        return (UINT)cmd->Command.AlphaBlend.SourceHasAlpha <= 1u;
    case DXGK_GDIOP_TRANSPARENTBLT:
        return (cmd->Command.TransparentBlt.Flags.Value & ~1u) == 0u;
    default:
        return FALSE;
    }
}

static ULONG g7_raster_pixel(const DXGK_RENDERKM_COMMAND *cmd, ULONG src, ULONG dst) {
    if (!cmd)
        return dst;
    switch (cmd->OpCode) {
    case DXGK_GDIOP_BITBLT:
        switch (cmd->Command.BitBlt.Rop) {
        case DXGK_GDIROP_SRCCOPY:
            return src;
        case DXGK_GDIROP_SRCINVERT:
            return dst ^ src;
        case DXGK_GDIROP_SRCAND:
            return dst & src;
        case DXGK_GDIROP_SRCOR:
            return dst | src;
        case DXGK_GDIROP_ROP3:
            if (!g7_raster_bitblt_rop3_ok(cmd->Command.BitBlt.Rop3))
                return dst;
            return g7_raster_rop2((UINT)cmd->Command.BitBlt.Rop3 & 0x0Fu, src, dst);
        default:
            return dst;
        }
    case DXGK_GDIOP_COLORFILL: {
        ULONG color = cmd->Command.ColorFill.Color;
        switch (cmd->Command.ColorFill.Rop) {
        case DXGK_GDIROPCF_PATCOPY:
            return color;
        case DXGK_GDIROPCF_PATINVERT:
            return dst ^ color;
        case DXGK_GDIROPCF_PDXN:
            return ~(color ^ dst);
        case DXGK_GDIROPCF_DSTINVERT:
            return ~dst;
        case DXGK_GDIROPCF_PATAND:
            return dst & color;
        case DXGK_GDIROPCF_PATOR:
            return dst | color;
        case DXGK_GDIROPCF_ROP3: {
            WORD rop3 = cmd->Command.ColorFill.Rop3;
            if (!g7_raster_colorfill_rop3_ok(rop3))
                return dst;
            return g7_raster_rop2((((UINT)rop3 >> 2) & 0x0Cu) | ((UINT)rop3 & 0x03u), color, dst);
        }
        default:
            return dst;
        }
    }
    case DXGK_GDIOP_ALPHABLEND:
        if ((UINT)cmd->Command.AlphaBlend.SourceHasAlpha > 1u)
            return dst;
        return g7_raster_alphablend(&cmd->Command.AlphaBlend, src, dst);
    case DXGK_GDIOP_TRANSPARENTBLT: {
        const DXGK_GDIARG_TRANSPARENTBLT *tb = &cmd->Command.TransparentBlt;
        if ((tb->Flags.Value & ~1u) != 0u)
            return dst;
        ULONG mask = tb->Flags.HonorAlpha ? 0xFFFFFFFFu : 0x00FFFFFFu;
        return ((src ^ tb->Color) & mask) == 0u ? dst : src;
    }
    default:
        return dst;
    }
}
