/* Freestanding Windows 7 WDDM 1.1 PS20 depth and stencil helpers.
 *
 * Included under G7_LAB_PS20 after umd_kmd.h and umd_ps.inc in umd.c.
 * Supports D3DDDIFMT_D24S8 (24-bit depth in bits [23:0], 8-bit stencil in
 * bits [31:24]), D3DDDIFMT_D24X8 (24-bit depth in bits [23:0]), and 16-bit
 * D3DDDIFMT_D16 / D3DDDIFMT_D16_LOCKABLE. See UMD_DEPTH_FAILURE_MODES.md.
 */

static FLOAT umd_depth_clamp01(FLOAT z) {
    if (!(z > 0.0f))
        return 0.0f;
    if (z >= 1.0f)
        return 1.0f;
    return z;
}

static UINT32 umd_depth_quantize(D3DDDIFORMAT fmt, FLOAT z) {
    double zd = (double)umd_depth_clamp01(z);
    if (fmt == D3DDDIFMT_D16 || fmt == D3DDDIFMT_D16_LOCKABLE) {
        UINT32 q = (UINT32)(zd * 65535.0 + 0.5);
        return (q > 0xFFFFu) ? 0xFFFFu : q;
    }
    UINT32 q = (UINT32)(zd * 16777215.0 + 0.5);
    return (q > 0x00FFFFFFu) ? 0x00FFFFFFu : q;
}

static BOOLEAN umd_depth_cmp(UINT func, UINT32 lhs, UINT32 rhs) {
    switch (func) {
    case D3DCMP_NEVER:        return FALSE;
    case D3DCMP_LESS:         return lhs < rhs;
    case D3DCMP_EQUAL:        return lhs == rhs;
    case D3DCMP_LESSEQUAL:    return lhs <= rhs;
    case D3DCMP_GREATER:      return lhs > rhs;
    case D3DCMP_NOTEQUAL:     return lhs != rhs;
    case D3DCMP_GREATEREQUAL: return lhs >= rhs;
    case D3DCMP_ALWAYS:
    default:                  return TRUE;
    }
}

static UINT32 umd_stencil_op(UINT op, UINT32 old_s, UINT32 ref) {
    switch (op) {
    case D3DSTENCILOP_ZERO:    return 0u;
    case D3DSTENCILOP_REPLACE: return ref & 0xFFu;
    case D3DSTENCILOP_INCRSAT: return (old_s < 255u) ? (old_s + 1u) : 255u;
    case D3DSTENCILOP_DECRSAT: return (old_s > 0u) ? (old_s - 1u) : 0u;
    case D3DSTENCILOP_INVERT:  return (~old_s) & 0xFFu;
    case D3DSTENCILOP_INCR:    return (old_s + 1u) & 0xFFu;
    case D3DSTENCILOP_DECR:    return (old_s - 1u) & 0xFFu;
    case D3DSTENCILOP_KEEP:
    default:                   return old_s & 0xFFu;
    }
}

static void umd_depth_clear_rect(UINT8 *base, UINT pitch, D3DDDIFORMAT fmt, RECT r,
                                 BOOLEAN clear_z, FLOAT fill_depth,
                                 BOOLEAN clear_s, UINT32 fill_stencil) {
    UINT w = (UINT)(r.right - r.left);
    if (fmt == D3DDDIFMT_D16 || fmt == D3DDDIFMT_D16_LOCKABLE) {
        if (!clear_z)
            return;
        UINT16 qz = (UINT16)umd_depth_quantize(fmt, fill_depth);
        for (LONG y = r.top; y < r.bottom; y++) {
            UINT16 *row = (UINT16 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
            for (UINT x = 0u; x < w; x++)
                row[x] = qz;
        }
        return;
    }

    BOOLEAN has_s = umd_depth_has_stencil(fmt);
    if (!has_s)
        clear_s = FALSE;
    if (!clear_z && !clear_s)
        return;

    UINT32 qz = clear_z ? (umd_depth_quantize(fmt, fill_depth) & 0x00FFFFFFu) : 0u;
    UINT32 qs = clear_s ? ((fill_stencil & 0xFFu) << 24u) : 0u;

    if (!has_s || (clear_z && clear_s)) {
        UINT32 val = qz | qs;
        for (LONG y = r.top; y < r.bottom; y++) {
            UINT32 *row = (UINT32 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
            for (UINT x = 0u; x < w; x++)
                row[x] = val;
        }
    } else if (clear_z) {
        for (LONG y = r.top; y < r.bottom; y++) {
            UINT32 *row = (UINT32 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
            for (UINT x = 0u; x < w; x++)
                row[x] = (row[x] & 0xFF000000u) | qz;
        }
    } else {
        for (LONG y = r.top; y < r.bottom; y++) {
            UINT32 *row = (UINT32 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
            for (UINT x = 0u; x < w; x++)
                row[x] = (row[x] & 0x00FFFFFFu) | qs;
        }
    }
}

static void umd_depth_fill_rect(UINT8 *base, UINT pitch, D3DDDIFORMAT fmt, RECT r,
                                UINT32 raw_depth) {
    UINT w = (UINT)(r.right - r.left);
    if (fmt == D3DDDIFMT_D16 || fmt == D3DDDIFMT_D16_LOCKABLE) {
        UINT16 val = (UINT16)(raw_depth & 0xFFFFu);
        for (LONG y = r.top; y < r.bottom; y++) {
            UINT16 *row = (UINT16 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
            for (UINT x = 0u; x < w; x++)
                row[x] = val;
        }
        return;
    }

    UINT32 val = (fmt == D3DDDIFMT_D24X8) ? (raw_depth & 0x00FFFFFFu) : raw_depth;
    for (LONG y = r.top; y < r.bottom; y++) {
        UINT32 *row = (UINT32 *)(base + (SIZE_T)y * (SIZE_T)pitch) + r.left;
        for (UINT x = 0u; x < w; x++)
            row[x] = val;
    }
}

static BOOLEAN umd_depth_stencil_test_and_write(UINT8 *ds_ptr, UINT ds_pitch,
                                                UINT ds_width, UINT ds_height,
                                                D3DDDIFORMAT ds_fmt,
                                                BOOLEAN use_z, BOOLEAN use_stencil,
                                                const G7_PIPELINE_STATE *st,
                                                LONG x, LONG y, FLOAT z,
                                                BOOLEAN is_ccw) {
    if (!ds_ptr || (!use_z && !use_stencil))
        return TRUE;
    if (x < 0 || y < 0 || (UINT)x >= ds_width || (UINT)y >= ds_height)
        return TRUE;

    BOOLEAN is16 = (ds_fmt == D3DDDIFMT_D16 || ds_fmt == D3DDDIFMT_D16_LOCKABLE) ? TRUE : FALSE;
    BOOLEAN has_s = umd_depth_has_stencil(ds_fmt);
    if (!has_s)
        use_stencil = FALSE;
    if (!use_z && !use_stencil)
        return TRUE;

    UINT32 old_z = 0u;
    UINT32 old_s = 0u;
    UINT16 *p16 = NULL;
    UINT32 *p32 = NULL;

    if (is16) {
        p16 = (UINT16 *)(ds_ptr + (SIZE_T)y * (SIZE_T)ds_pitch) + x;
        old_z = (UINT32)(*p16);
    } else {
        p32 = (UINT32 *)(ds_ptr + (SIZE_T)y * (SIZE_T)ds_pitch) + x;
        UINT32 raw = *p32;
        old_z = raw & 0x00FFFFFFu;
        old_s = (raw >> 24u) & 0xFFu;
    }

    UINT32 new_s = old_s;
    UINT32 s_ref = st->rs[D3DDDIRS_STENCILREF] & 0xFFu;
    UINT32 s_rmask = st->rs[D3DDDIRS_STENCILMASK] & 0xFFu;
    UINT32 s_wmask = st->rs[D3DDDIRS_STENCILWRITEMASK] & 0xFFu;
    UINT s_func = D3DCMP_ALWAYS;
    UINT s_fail_op = D3DSTENCILOP_KEEP;
    UINT s_zfail_op = D3DSTENCILOP_KEEP;
    UINT s_pass_op = D3DSTENCILOP_KEEP;

    if (use_stencil) {
        BOOLEAN use_ccw = (is_ccw && st->rs[D3DDDIRS_TWOSIDEDSTENCILMODE]) ? TRUE : FALSE;
        if (use_ccw) {
            s_func     = st->rs[D3DDDIRS_CCW_STENCILFUNC];
            s_fail_op  = st->rs[D3DDDIRS_CCW_STENCILFAIL];
            s_zfail_op = st->rs[D3DDDIRS_CCW_STENCILZFAIL];
            s_pass_op  = st->rs[D3DDDIRS_CCW_STENCILPASS];
        } else {
            s_func     = st->rs[D3DDDIRS_STENCILFUNC];
            s_fail_op  = st->rs[D3DDDIRS_STENCILFAIL];
            s_zfail_op = st->rs[D3DDDIRS_STENCILZFAIL];
            s_pass_op  = st->rs[D3DDDIRS_STENCILPASS];
        }

        /* D3D9 spec: ((ref & mask) stencilfn (stencil & mask)) */
        if (!umd_depth_cmp(s_func, s_ref & s_rmask, old_s & s_rmask)) {
            UINT32 op_s = umd_stencil_op(s_fail_op, old_s, s_ref);
            new_s = (old_s & ~s_wmask) | (op_s & s_wmask);
            if (!is16 && new_s != old_s)
                *p32 = (old_z & 0x00FFFFFFu) | (new_s << 24u);
            return FALSE;
        }
    }

    UINT32 new_z = old_z;
    if (use_z) {
        UINT32 cand_z = umd_depth_quantize(ds_fmt, z);
        if (!umd_depth_cmp(st->rs[D3DDDIRS_ZFUNC], cand_z, old_z)) {
            if (use_stencil) {
                UINT32 op_s = umd_stencil_op(s_zfail_op, old_s, s_ref);
                new_s = (old_s & ~s_wmask) | (op_s & s_wmask);
                if (!is16 && new_s != old_s)
                    *p32 = (old_z & 0x00FFFFFFu) | (new_s << 24u);
            }
            return FALSE;
        }
        if (st->rs[D3DDDIRS_ZWRITEENABLE])
            new_z = cand_z;
    }

    if (use_stencil) {
        UINT32 op_s = umd_stencil_op(s_pass_op, old_s, s_ref);
        new_s = (old_s & ~s_wmask) | (op_s & s_wmask);
    }

    if (is16) {
        if (new_z != old_z)
            *p16 = (UINT16)new_z;
    } else if (new_z != old_z || new_s != old_s) {
        *p32 = (new_z & 0x00FFFFFFu) | (has_s ? (new_s << 24u) : 0u);
    }

    return TRUE;
}
