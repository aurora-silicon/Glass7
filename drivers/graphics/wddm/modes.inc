/* VidPN negotiation. Dynamic multi-mode identity display on one output. */
#ifdef G7_PANEL
#define G7_DEFAULT_W 1728u
#define G7_DEFAULT_H 1117u
#define G7_DEFAULT_TOTAL_H 1150u
#else
#define G7_DEFAULT_W 800u
#define G7_DEFAULT_H 600u
#define G7_DEFAULT_TOTAL_H 628u
#endif

static volatile UINT g_g7_active_w = G7_DEFAULT_W;
static volatile UINT g_g7_active_h = G7_DEFAULT_H;
static volatile UINT g_g7_active_total_h = G7_DEFAULT_TOTAL_H;

/* Dynamic active geometry aliases consumed by present.inc and dispatch.inc. */
#define WIDTH        ((UINT)g_g7_active_w)
#define HEIGHT       ((UINT)g_g7_active_h)
#define TOTAL_HEIGHT ((UINT)g_g7_active_total_h)

static BOOLEAN g7_is_generic_bios_mode(UINT w, UINT h) {
    return ((w == 640u && h == 480u) ||
            (w == 800u && h == 600u) ||
            (w == 1024u && h == 768u))
               ? TRUE
               : FALSE;
}

static BOOLEAN g7_os_needs_three_primaries(void) {
    RTL_OSVERSIONINFOW os;
    RtlZeroMemory(&os, sizeof(os));
    os.dwOSVersionInfoSize = sizeof(os);
    if (!NT_SUCCESS(RtlGetVersion(&os)))
        return TRUE;
    return (os.dwMajorVersion > 6u ||
            (os.dwMajorVersion == 6u && os.dwMinorVersion >= 2u))
               ? TRUE
               : FALSE;
}

static BOOLEAN g7_mode_valid(const ADAPTER *a, UINT w, UINT h, UINT min_primaries) {
    if (!a || w < 640u || h < 480u || w > 4096u || h > 4096u || (w & 7u) != 0u ||
        min_primaries == 0u)
        return FALSE;
    UINT64 bytes = (UINT64)g7_primary_stride(w) * (UINT64)h;
    return (bytes != 0ull && bytes * (UINT64)min_primaries <= (UINT64)a->bytes) ? TRUE : FALSE;
}

static INT g7_find_mode(const ADAPTER *a, UINT w, UINT h) {
    if (!a)
        return -1;
    for (UINT i = 0u; i < a->mode_count; ++i) {
        if (a->modes[i].w == w && a->modes[i].h == h)
            return (INT)i;
    }
    return -1;
}

static void g7_add_mode(ADAPTER *a, UINT w, UINT h, UINT min_primaries) {
    if (!a || a->mode_count >= G7_MAX_MODES || !g7_mode_valid(a, w, h, min_primaries))
        return;
    if (g7_find_mode(a, w, h) >= 0)
        return;
    a->modes[a->mode_count].w = w;
    a->modes[a->mode_count].h = h;
    a->mode_count++;
}

static BOOLEAN g7_hz_valid(const ADAPTER *a, UINT hz) {
    if (hz == 60u)
        return TRUE;
    return (a && a->max_hz > 60u && hz == a->max_hz) ? TRUE : FALSE;
}

static UINT g7_signal_hz(const D3DKMDT_VIDEO_SIGNAL_INFO *sig, UINT fallback_hz) {
    if (!sig)
        return fallback_hz;
    UINT num = sig->VSyncFreq.Numerator;
    UINT den = sig->VSyncFreq.Denominator;
    if (num == 0u || den == 0u ||
        num == D3DKMDT_FREQUENCY_NOTSPECIFIED ||
        den == D3DKMDT_FREQUENCY_NOTSPECIFIED)
        return fallback_hz;
    UINT64 hz = ((UINT64)num + (UINT64)(den / 2u)) / (UINT64)den;
    return (hz > 0xFFFFFFFFull) ? 0u : (UINT)hz;
}

static void g7_mode_totals(UINT w, UINT h, UINT hz, UINT *out_tw, UINT *out_th,
                           UINT *out_rate, D3DKMDT_VIDEO_SIGNAL_STANDARD *out_std) {
    if (hz < 60u || hz > 240u)
        hz = 60u;
    if (w == 800u && h == 600u && hz == 60u) {
        *out_tw = 1056u;
        *out_th = 628u;
        *out_rate = 40000000u;
        *out_std = D3DKMDT_VSS_VESA_DMT;
        return;
    }
    /* CVT reduced-blanking virtual timing (160 px H-blank, 33 lines V-blank @ hz). */
    UINT tw = w + 160u;
    UINT th = h + 33u;
    *out_tw = tw;
    *out_th = th;
    *out_rate = tw * th * hz;
    *out_std = D3DKMDT_VSS_OTHER;
}

static void g7_timing(D3DKMDT_VIDEO_SIGNAL_INFO *signal, UINT w, UINT h, UINT hz) {
    if (hz < 60u || hz > 240u)
        hz = 60u;
    UINT tw = 0u, th = 0u, rate = 0u;
    D3DKMDT_VIDEO_SIGNAL_STANDARD std = D3DKMDT_VSS_OTHER;
    g7_mode_totals(w, h, hz, &tw, &th, &rate, &std);
    signal->VideoStandard = std;
    signal->TotalSize = (D3DKMDT_2DREGION){tw, th};
    signal->ActiveSize = (D3DKMDT_2DREGION){w, h};
    if (std == D3DKMDT_VSS_VESA_DMT) {
        signal->VSyncFreq = (D3DDDI_RATIONAL){rate, tw * th};
        signal->HSyncFreq = (D3DDDI_RATIONAL){rate, tw};
    } else {
        signal->VSyncFreq = (D3DDDI_RATIONAL){hz, 1u};
        signal->HSyncFreq = (D3DDDI_RATIONAL){th * hz, 1u};
    }
    signal->PixelRate = rate;
    signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static void g7_set_active_mode(ADAPTER *a, UINT w, UINT h, UINT hz) {
    if (!g7_hz_valid(a, hz))
        hz = a->max_hz ? a->max_hz : 60u;
    UINT tw = 0u, th = 0u, rate = 0u;
    D3DKMDT_VIDEO_SIGNAL_STANDARD std = D3DKMDT_VSS_OTHER;
    g7_mode_totals(w, h, hz, &tw, &th, &rate, &std);
    a->cur_w = w;
    a->cur_h = h;
    a->cur_stride = g7_primary_stride(w);
    a->cur_total_w = tw;
    a->cur_total_h = th;
    a->cur_hz = hz;
    g_g7_active_w = w;
    g_g7_active_h = h;
    g_g7_active_total_h = th;
}

static void g7_init_modes(ADAPTER *a) {
    static const G7_MODE std_modes[] = {
        {  800u,  600u },
        { 1024u,  768u },
        { 1280u,  720u },
        { 1280u,  800u },
        { 1280u, 1024u },
        { 1728u, 1117u },
        { 1920u, 1080u },
        { 3456u, 2234u },
    };
#ifdef G7_PANEL
    static const G7_MODE retina_modes[] = {
        { 2560u, 1600u },
        { 2304u, 1440u },
        { 1920u, 1200u },
        { 1728u, 1080u },
        { 1728u, 1117u },
        { 1920u, 1080u },
        { 1280u,  800u },
        { 1280u,  720u },
        { 1024u,  768u },
        {  800u,  600u },
    };
#endif

    a->mode_count = 0u;
    RtlZeroMemory(a->modes, sizeof(a->modes));

    UINT std_primaries = 3u;
    UINT panel_primaries = g7_os_needs_three_primaries() ? 3u : 2u;

    UINT live_w = 0u, live_h = 0u;
    BOOLEAN live_valid = FALSE;
    BOOLEAN live_is_panel = FALSE;
    if (a->regs) {
        USHORT xres = READ_REGISTER_USHORT(a->regs + 0x280 + 1);
        USHORT yres = READ_REGISTER_USHORT(a->regs + 0x280 + 2);
        BOOLEAN is_panel = !g7_is_generic_bios_mode((UINT)xres, (UINT)yres);
        if (g7_mode_valid(a, (UINT)xres, (UINT)yres,
                          is_panel ? panel_primaries : std_primaries)) {
            live_w = (UINT)xres;
            live_h = (UINT)yres;
            live_valid = TRUE;
            live_is_panel = is_panel;
        }
    }

#ifdef G7_PANEL
    /* Multi-M-series notch-aware Retina mode list when live DCP panel geometry
     * is reported or BAR0 >= 96 MiB (Apple Silicon 128 MiB LFB). Index 0 is
     * below-notch native 1:1 (e.g. 3456x2160@120 Hz on 16" MBP, 3024x1890@120 Hz
     * on 14" MBP, 2880x1800@60 Hz on 15" MBA, 2560x1600@60 Hz on 13" MBA) with
     * full native and crisp 1.5x/2x Retina scaled modes immediately available.
     * Small-VRAM QEMU PANEL=1 builds (< 96 MiB, !disp_present) keep 1728x1117. */
    if (a->panel_w != 0u && a->panel_h != 0u) {
        UINT full_w = a->panel_w;
        UINT full_h = a->panel_h;
        UINT nat_w = full_w;
        UINT nat_h = (full_h > a->panel_notch_rows + 480u)
                         ? (full_h - a->panel_notch_rows)
                         : full_h;
        /* Index 0: below-notch native 1:1 (falls back to 2x scaled for >4096px iMac). */
        g7_add_mode(a, nat_w, nat_h, std_primaries);
        if (nat_h != full_h)
            g7_add_mode(a, full_w, full_h, std_primaries);
        /* Crisp panel-derived 1.5x and 2x scaled Retina modes. */
        UINT s15_w = ((nat_w * 2u) / 3u) & ~7u;
        UINT s15_h = (nat_h * 2u) / 3u;
        UINT s2_nat_w = (nat_w / 2u) & ~7u;
        UINT s2_nat_h = nat_h / 2u;
        UINT s2_full_w = (full_w / 2u) & ~7u;
        UINT s2_full_h = full_h / 2u;
        g7_add_mode(a, s15_w, s15_h, std_primaries);
        g7_add_mode(a, s2_nat_w, s2_nat_h, panel_primaries);
        g7_add_mode(a, s2_full_w, s2_full_h, panel_primaries);
        if (live_valid)
            g7_add_mode(a, live_w, live_h, live_is_panel ? panel_primaries : std_primaries);
        for (UINT i = 0u; i < RTL_NUMBER_OF(retina_modes); ++i)
            g7_add_mode(a, retina_modes[i].w, retina_modes[i].h, std_primaries);
        for (UINT i = 0u; i < RTL_NUMBER_OF(std_modes); ++i)
            g7_add_mode(a, std_modes[i].w, std_modes[i].h, std_primaries);
        a->pref_w = a->mode_count ? a->modes[0].w : 800u;
        a->pref_h = a->mode_count ? a->modes[0].h : 600u;
        g7_set_active_mode(a, a->pref_w, a->pref_h, a->max_hz ? a->max_hz : 60u);
        return;
    }

    if (a->bytes >= (96u << 20)) {
        /* 128 MiB BAR0 without explicit BAR2 PANEL_SIZE: infer M-series panel + notch
         * from live boot mode or default to 16" MBP below-notch 3456x2160. */
        UINT nat_w = 3456u, nat_h = 2160u;
        UINT full_w = 3456u, full_h = 2234u;
        if (a->irq && live_valid && live_is_panel) {
            if ((live_w == 1512u && live_h == 982u) || (live_w == 3024u && live_h == 1964u)) {
                nat_w = 3024u; nat_h = 1890u; full_w = 3024u; full_h = 1964u;
            } else if ((live_w == 1440u && live_h == 932u) || (live_w == 2880u && live_h == 1864u)) {
                nat_w = 2880u; nat_h = 1800u; full_w = 2880u; full_h = 1864u;
            } else if ((live_w == 1280u && live_h == 832u) || (live_w == 2560u && live_h == 1664u)) {
                nat_w = 2560u; nat_h = 1600u; full_w = 2560u; full_h = 1664u;
            } else if ((live_w == 1728u && live_h == 1117u) || (live_w == 3456u && live_h == 2234u) ||
                       (live_w == 3456u && live_h == 2160u)) {
                nat_w = 3456u; nat_h = 2160u; full_w = 3456u; full_h = 2234u;
            } else if (live_w <= 2048u && live_h <= 1152u &&
                       g7_mode_valid(a, live_w * 2u, live_h * 2u, std_primaries)) {
                nat_w = live_w * 2u; nat_h = live_h * 2u; full_w = nat_w; full_h = nat_h;
            } else {
                nat_w = live_w; nat_h = live_h; full_w = live_w; full_h = live_h;
            }
        }
        g7_add_mode(a, nat_w, nat_h, std_primaries);
        if (full_w != nat_w || full_h != nat_h)
            g7_add_mode(a, full_w, full_h, std_primaries);
        if (live_valid)
            g7_add_mode(a, live_w, live_h, live_is_panel ? panel_primaries : std_primaries);
        for (UINT i = 0u; i < RTL_NUMBER_OF(retina_modes); ++i)
            g7_add_mode(a, retina_modes[i].w, retina_modes[i].h, std_primaries);
        for (UINT i = 0u; i < RTL_NUMBER_OF(std_modes); ++i)
            g7_add_mode(a, std_modes[i].w, std_modes[i].h, std_primaries);
        a->pref_w = a->mode_count ? a->modes[0].w : 800u;
        a->pref_h = a->mode_count ? a->modes[0].h : 600u;
        g7_set_active_mode(a, a->pref_w, a->pref_h, a->max_hz ? a->max_hz : 60u);
        return;
    }
#endif

    UINT pref_w = G7_DEFAULT_W;
    UINT pref_h = G7_DEFAULT_H;
#ifdef G7_PANEL
    UINT pref_primaries = panel_primaries;
#else
    UINT pref_primaries = std_primaries;
#endif
    if (a->irq && live_valid && live_is_panel) {
        pref_w = live_w;
        pref_h = live_h;
        pref_primaries = panel_primaries;
    }

    if (!g7_mode_valid(a, pref_w, pref_h, pref_primaries)) {
        pref_w = 800u;
        pref_h = 600u;
        pref_primaries = std_primaries;
    }

    /* Index 0 is always the preferred mode advertised to VidPN. */
    g7_add_mode(a, pref_w, pref_h, pref_primaries);
    if (live_valid)
        g7_add_mode(a, live_w, live_h, live_is_panel ? panel_primaries : std_primaries);
#ifdef G7_PANEL
    g7_add_mode(a, 1728u, 1117u, panel_primaries);
#endif
    for (UINT i = 0u; i < RTL_NUMBER_OF(std_modes); ++i)
        g7_add_mode(a, std_modes[i].w, std_modes[i].h, std_primaries);

    a->pref_w = a->mode_count ? a->modes[0].w : 800u;
    a->pref_h = a->mode_count ? a->modes[0].h : 600u;
    g7_set_active_mode(a, a->pref_w, a->pref_h, a->max_hz ? a->max_hz : 60u);
}

static NTSTATUS G7QueryVidPnHWCapability(IN_CONST_HANDLE a,
                                         INOUT_PDXGKARG_QUERYVIDPNHWCAPABILITY q) {
    trace("QueryVidPnHW", q->TargetId);
    RtlZeroMemory(&q->VidPnHWCaps, sizeof(q->VidPnHWCaps));
    return STATUS_SUCCESS;
}
static NTSTATUS G7IsSupportedVidPn(IN_CONST_HANDLE device, INOUT_PDXGKARG_ISSUPPORTEDVIDPN q) {
    ADAPTER *a = device;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const D3DKMDT_VIDPN_PRESENT_PATH *path;
    SIZE_T n = 0;
    trace("Supported", !!q->hDesiredVidPn);
    q->IsVidPnSupported = TRUE;
    if (!q->hDesiredVidPn)
        return STATUS_SUCCESS;
    NTSTATUS s =
        a->k.DxgkCbQueryVidPnInterface(q->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = v->pfnGetTopology(q->hDesiredVidPn, &top, &ti);
    if (!NT_SUCCESS(s))
        return s;
    s = ti->pfnGetNumPaths(top, &n);
    if (!NT_SUCCESS(s) || n == 0)
        return s;
    q->IsVidPnSupported = FALSE;
    if (n != 1)
        return STATUS_SUCCESS;
    s = ti->pfnAcquireFirstPathInfo(top, &path);
    if (!NT_SUCCESS(s))
        return s;
    BOOLEAN path_ok = (path->VidPnSourceId == 0 && path->VidPnTargetId == 0) ? TRUE : FALSE;
    ti->pfnReleasePathInfo(top, path);
    if (!path_ok)
        return STATUS_SUCCESS;

    /* Validate any pinned source/target modes against our identity-only mode table. */
    BOOLEAN has_src = FALSE, has_tgt = FALSE;
    UINT sw = 0u, sh = 0u, tw = 0u, th = 0u;
    {
        const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
        D3DKMDT_HVIDPNSOURCEMODESET sset;
        if (NT_SUCCESS(v->pfnAcquireSourceModeSet(q->hDesiredVidPn, 0, &sset, &si))) {
            const D3DKMDT_VIDPN_SOURCE_MODE *sm = NULL;
            if (NT_SUCCESS(si->pfnAcquirePinnedModeInfo(sset, &sm)) && sm) {
                const D3DKMDT_GRAPHICS_RENDERING_FORMAT *f = &sm->Format.Graphics;
                BOOLEAN ok = (sm->Type == D3DKMDT_RMT_GRAPHICS &&
                              f->PixelFormat == D3DDDIFMT_A8R8G8B8 &&
                              f->Stride == g7_primary_stride(f->PrimSurfSize.cx) &&
                              g7_find_mode(a, f->PrimSurfSize.cx, f->PrimSurfSize.cy) >= 0)
                                 ? TRUE
                                 : FALSE;
                sw = f->PrimSurfSize.cx;
                sh = f->PrimSurfSize.cy;
                has_src = TRUE;
                si->pfnReleaseModeInfo(sset, sm);
                if (!ok) {
                    v->pfnReleaseSourceModeSet(q->hDesiredVidPn, sset);
                    return STATUS_SUCCESS;
                }
            }
            v->pfnReleaseSourceModeSet(q->hDesiredVidPn, sset);
        }
    }
    {
        const DXGK_VIDPNTARGETMODESET_INTERFACE *tmi;
        D3DKMDT_HVIDPNTARGETMODESET tset;
        if (NT_SUCCESS(v->pfnAcquireTargetModeSet(q->hDesiredVidPn, 0, &tset, &tmi))) {
            const D3DKMDT_VIDPN_TARGET_MODE *tm = NULL;
            if (NT_SUCCESS(tmi->pfnAcquirePinnedModeInfo(tset, &tm)) && tm) {
                tw = tm->VideoSignalInfo.ActiveSize.cx;
                th = tm->VideoSignalInfo.ActiveSize.cy;
                UINT thz = g7_signal_hz(&tm->VideoSignalInfo, a->max_hz ? a->max_hz : 60u);
                BOOLEAN ok = (g7_find_mode(a, tw, th) >= 0 && g7_hz_valid(a, thz)) ? TRUE : FALSE;
                has_tgt = TRUE;
                tmi->pfnReleaseModeInfo(tset, tm);
                if (!ok) {
                    v->pfnReleaseTargetModeSet(q->hDesiredVidPn, tset);
                    return STATUS_SUCCESS;
                }
            }
            v->pfnReleaseTargetModeSet(q->hDesiredVidPn, tset);
        }
    }
    if (has_src && has_tgt && (sw != tw || sh != th))
        return STATUS_SUCCESS;

    q->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS G7RecommendMonitorModes(IN_CONST_HANDLE ctx,
                                        IN_CONST_PDXGKARG_RECOMMENDMONITORMODES_CONST q) {
    ADAPTER *a = ctx;
    const DXGK_MONITORSOURCEMODESET_INTERFACE *i = q->pMonitorSourceModeSetInterface;
    D3DKMDT_HMONITORSOURCEMODESET set = q->hMonitorSourceModeSet;
    UINT rates[2];
    UINT rate_cnt = 0u;
    UINT max_hz = a->max_hz ? a->max_hz : 60u;
    rates[rate_cnt++] = max_hz;
    if (max_hz > 60u)
        rates[rate_cnt++] = 60u;
    trace("Monitor", q->VideoPresentTargetId);
    for (UINT idx = 0u; idx < a->mode_count; ++idx) {
        for (UINT r = 0u; r < rate_cnt; ++r) {
            D3DKMDT_MONITOR_SOURCE_MODE *m;
            NTSTATUS s = i->pfnCreateNewModeInfo(set, &m);
            if (!NT_SUCCESS(s))
                return s;
            g7_timing(&m->VideoSignalInfo, a->modes[idx].w, a->modes[idx].h, rates[r]);
            m->ColorBasis = D3DKMDT_CB_SRGB;
            m->ColorCoeffDynamicRanges = (D3DKMDT_COLOR_COEFF_DYNAMIC_RANGES){8, 8, 8, 0};
            m->Origin = D3DKMDT_MCO_DRIVER;
            m->Preference =
                (idx == 0u && r == 0u) ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
            s = i->pfnAddMode(set, m);
            if (!NT_SUCCESS(s)) {
                i->pfnReleaseModeInfo(set, m);
                if (s != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
                    trace("MonitorMode", s);
                    return s;
                }
            }
        }
    }
    trace("MonitorMode", STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
static NTSTATUS source_modes(const ADAPTER *a, const DXGK_VIDPN_INTERFACE *v, D3DKMDT_HVIDPN pn) {
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *i;
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    NTSTATUS s = v->pfnAcquireSourceModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(s) && pinned)
        i->pfnReleaseModeInfo(set, pinned);
    v->pfnReleaseSourceModeSet(pn, set);
    if (!NT_SUCCESS(s) || pinned)
        return s;

    /* Respect identity scaling: if target mode is already pinned, offer only matching size. */
    BOOLEAN has_target_pin = FALSE;
    UINT pin_w = 0u, pin_h = 0u;
    {
        const DXGK_VIDPNTARGETMODESET_INTERFACE *tmi;
        D3DKMDT_HVIDPNTARGETMODESET tset;
        if (NT_SUCCESS(v->pfnAcquireTargetModeSet(pn, 0, &tset, &tmi))) {
            const D3DKMDT_VIDPN_TARGET_MODE *tp = NULL;
            if (NT_SUCCESS(tmi->pfnAcquirePinnedModeInfo(tset, &tp)) && tp) {
                pin_w = tp->VideoSignalInfo.ActiveSize.cx;
                pin_h = tp->VideoSignalInfo.ActiveSize.cy;
                has_target_pin = TRUE;
                tmi->pfnReleaseModeInfo(tset, tp);
            }
            v->pfnReleaseTargetModeSet(pn, tset);
        }
    }

    s = v->pfnCreateNewSourceModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    for (UINT idx = 0u; idx < a->mode_count; ++idx) {
        UINT w = a->modes[idx].w;
        UINT h = a->modes[idx].h;
        if (has_target_pin && (w != pin_w || h != pin_h))
            continue;
        D3DKMDT_VIDPN_SOURCE_MODE *m;
        s = i->pfnCreateNewModeInfo(set, &m);
        if (!NT_SUCCESS(s))
            break;
        m->Type = D3DKMDT_RMT_GRAPHICS;
        m->Format.Graphics.PrimSurfSize = (D3DKMDT_2DREGION){w, h};
        m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
        m->Format.Graphics.Stride = g7_primary_stride(w);
        m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        m->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
        m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        s = i->pfnAddMode(set, m);
        if (!NT_SUCCESS(s)) {
            i->pfnReleaseModeInfo(set, m);
            if (s != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                break;
            s = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(s))
        s = v->pfnAssignSourceModeSet(pn, 0, set);
    if (!NT_SUCCESS(s))
        v->pfnReleaseSourceModeSet(pn, set);
    return s;
}
static NTSTATUS target_modes(const ADAPTER *a, const DXGK_VIDPN_INTERFACE *v, D3DKMDT_HVIDPN pn) {
    const DXGK_VIDPNTARGETMODESET_INTERFACE *i;
    D3DKMDT_HVIDPNTARGETMODESET set;
    const D3DKMDT_VIDPN_TARGET_MODE *pinned = NULL;
    NTSTATUS s = v->pfnAcquireTargetModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(s) && pinned)
        i->pfnReleaseModeInfo(set, pinned);
    v->pfnReleaseTargetModeSet(pn, set);
    if (!NT_SUCCESS(s) || pinned)
        return s;

    /* Respect identity scaling: if source mode is already pinned, offer only matching size. */
    BOOLEAN has_source_pin = FALSE;
    UINT pin_w = 0u, pin_h = 0u;
    {
        const DXGK_VIDPNSOURCEMODESET_INTERFACE *smi;
        D3DKMDT_HVIDPNSOURCEMODESET sset;
        if (NT_SUCCESS(v->pfnAcquireSourceModeSet(pn, 0, &sset, &smi))) {
            const D3DKMDT_VIDPN_SOURCE_MODE *sp = NULL;
            if (NT_SUCCESS(smi->pfnAcquirePinnedModeInfo(sset, &sp)) && sp) {
                pin_w = sp->Format.Graphics.PrimSurfSize.cx;
                pin_h = sp->Format.Graphics.PrimSurfSize.cy;
                has_source_pin = TRUE;
                smi->pfnReleaseModeInfo(sset, sp);
            }
            v->pfnReleaseSourceModeSet(pn, sset);
        }
    }

    UINT rates[2];
    UINT rate_cnt = 0u;
    UINT max_hz = a->max_hz ? a->max_hz : 60u;
    rates[rate_cnt++] = max_hz;
    if (max_hz > 60u)
        rates[rate_cnt++] = 60u;

    s = v->pfnCreateNewTargetModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    for (UINT idx = 0u; idx < a->mode_count; ++idx) {
        UINT w = a->modes[idx].w;
        UINT h = a->modes[idx].h;
        if (has_source_pin && (w != pin_w || h != pin_h))
            continue;
        for (UINT r = 0u; r < rate_cnt; ++r) {
            D3DKMDT_VIDPN_TARGET_MODE *m;
            s = i->pfnCreateNewModeInfo(set, &m);
            if (!NT_SUCCESS(s))
                break;
            g7_timing(&m->VideoSignalInfo, w, h, rates[r]);
            m->Preference = ((has_source_pin || idx == 0u) && r == 0u) ? D3DKMDT_MP_PREFERRED
                                                                       : D3DKMDT_MP_NOTPREFERRED;
            s = i->pfnAddMode(set, m);
            if (!NT_SUCCESS(s)) {
                i->pfnReleaseModeInfo(set, m);
                if (s != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                    break;
                s = STATUS_SUCCESS;
            }
        }
        if (!NT_SUCCESS(s))
            break;
    }
    if (NT_SUCCESS(s))
        s = v->pfnAssignTargetModeSet(pn, 0, set);
    if (!NT_SUCCESS(s))
        v->pfnReleaseTargetModeSet(pn, set);
    return s;
}
static NTSTATUS add_identity_path(const DXGK_VIDPN_INTERFACE *v, D3DKMDT_HVIDPN pn,
                                  BOOLEAN pin_transform) {
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    D3DKMDT_HVIDPNTOPOLOGY top;
    D3DKMDT_VIDPN_PRESENT_PATH *path;
    NTSTATUS s = v->pfnGetTopology(pn, &top, &ti);
    if (!NT_SUCCESS(s))
        return s;
    s = ti->pfnCreateNewPathInfo(top, &path);
    if (!NT_SUCCESS(s))
        return s;
    path->VidPnSourceId = 0;
    path->VidPnTargetId = 0;
    path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    path->ContentTransformation.Scaling =
        pin_transform ? D3DKMDT_VPPS_IDENTITY : D3DKMDT_VPPS_UNPINNED;
    path->ContentTransformation.ScalingSupport =
        (D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT){.Identity = 1};
    path->ContentTransformation.Rotation =
        pin_transform ? D3DKMDT_VPPR_IDENTITY : D3DKMDT_VPPR_UNPINNED;
    path->ContentTransformation.RotationSupport =
        (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT){.Identity = 1};
    path->VisibleFromActiveTLOffset = (D3DKMDT_2DOFFSET){0, 0};
    path->VisibleFromActiveBROffset = (D3DKMDT_2DOFFSET){0, 0};
    path->VidPnTargetColorBasis = D3DKMDT_CB_SRGB;
    path->VidPnTargetColorCoeffDynamicRanges = (D3DKMDT_COLOR_COEFF_DYNAMIC_RANGES){8, 8, 8, 0};
    path->Content = D3DKMDT_VPPC_GRAPHICS;
    path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;
    path->CopyProtection.CopyProtectionSupport =
        (D3DKMDT_VIDPN_PRESENT_PATH_COPYPROTECTION_SUPPORT){.NoProtection = 1};
    path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;
    path->GammaRamp.DataSize = 0;
    path->GammaRamp.Data.pRaw = NULL;
    s = ti->pfnAddPath(top, path);
    if (!NT_SUCCESS(s))
        ti->pfnReleasePathInfo(top, path);
    return s;
}
static NTSTATUS
G7RecommendVidPnTopology(IN_CONST_HANDLE ctx,
                         IN_CONST_PDXGKARG_RECOMMENDVIDPNTOPOLOGY_CONST q) {
    ADAPTER *a = ctx;
    const DXGK_VIDPN_INTERFACE *v;
    trace("RecommendTopology", q->VidPnSourceId);
    if (q->VidPnSourceId != D3DDDI_ID_ALL && q->VidPnSourceId != 0)
        return STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY;
    NTSTATUS s = a->k.DxgkCbQueryVidPnInterface(q->hVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = add_identity_path(v, q->hVidPn, FALSE);
    if (s == STATUS_GRAPHICS_PATH_ALREADY_IN_TOPOLOGY)
        s = STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY;
    trace("RecommendTopologyDone", s);
    return s;
}
static NTSTATUS
G7RecommendFunctionalVidPn(IN_CONST_HANDLE ctx,
                           IN_CONST_PDXGKARG_RECOMMENDFUNCTIONALVIDPN_CONST q) {
    ADAPTER *a = ctx;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ti;
    D3DKMDT_HVIDPNSOURCEMODESET sset;
    D3DKMDT_HVIDPNTARGETMODESET tset;
    D3DKMDT_VIDPN_SOURCE_MODE *sm;
    D3DKMDT_VIDPN_TARGET_MODE *tm;
    D3DKMDT_HVIDPN pn = q->hRecommendedFunctionalVidPn;
    trace("RecommendFunctional", q->RequestReason);
    NTSTATUS s = a->k.DxgkCbQueryVidPnInterface(pn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = add_identity_path(v, pn, TRUE);
    if (s == STATUS_GRAPHICS_PATH_ALREADY_IN_TOPOLOGY)
        s = STATUS_SUCCESS;
    if (!NT_SUCCESS(s))
        return s;
    UINT pw = a->pref_w ? a->pref_w : G7_DEFAULT_W;
    UINT ph = a->pref_h ? a->pref_h : G7_DEFAULT_H;
    s = v->pfnCreateNewSourceModeSet(pn, 0, &sset, &si);
    if (!NT_SUCCESS(s))
        return s;
    s = si->pfnCreateNewModeInfo(sset, &sm);
    if (NT_SUCCESS(s)) {
        D3DKMDT_VIDEO_PRESENT_SOURCE_MODE_ID sid = sm->Id;
        sm->Type = D3DKMDT_RMT_GRAPHICS;
        sm->Format.Graphics.PrimSurfSize = (D3DKMDT_2DREGION){pw, ph};
        sm->Format.Graphics.VisibleRegionSize = sm->Format.Graphics.PrimSurfSize;
        sm->Format.Graphics.Stride = g7_primary_stride(pw);
        sm->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        sm->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
        sm->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        s = si->pfnAddMode(sset, sm);
        if (!NT_SUCCESS(s))
            si->pfnReleaseModeInfo(sset, sm);
        else
            s = si->pfnPinMode(sset, sid);
        if (NT_SUCCESS(s))
            s = v->pfnAssignSourceModeSet(pn, 0, sset);
    }
    if (!NT_SUCCESS(s)) {
        v->pfnReleaseSourceModeSet(pn, sset);
        return s;
    }
    s = v->pfnCreateNewTargetModeSet(pn, 0, &tset, &ti);
    if (!NT_SUCCESS(s))
        return s;
    s = ti->pfnCreateNewModeInfo(tset, &tm);
    if (NT_SUCCESS(s)) {
        D3DKMDT_VIDEO_PRESENT_TARGET_MODE_ID tid = tm->Id;
        g7_timing(&tm->VideoSignalInfo, pw, ph, a->max_hz ? a->max_hz : 60u);
        tm->Preference = D3DKMDT_MP_PREFERRED;
        s = ti->pfnAddMode(tset, tm);
        if (!NT_SUCCESS(s))
            ti->pfnReleaseModeInfo(tset, tm);
        else
            s = ti->pfnPinMode(tset, tid);
        if (NT_SUCCESS(s))
            s = v->pfnAssignTargetModeSet(pn, 0, tset);
    }
    if (!NT_SUCCESS(s))
        v->pfnReleaseTargetModeSet(pn, tset);
    trace("RecommendFunctionalDone", s);
    return s;
}
static NTSTATUS G7EnumVidPnCofuncModality(IN_CONST_HANDLE ctx,
                                          IN_CONST_PDXGKARG_ENUMVIDPNCOFUNCMODALITY_CONST q) {
    ADAPTER *a = ctx;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const D3DKMDT_VIDPN_PRESENT_PATH *path;
    D3DKMDT_HVIDPN pn = q->hConstrainingVidPn;
    trace("EnumVidPn", q->EnumPivotType);
    NTSTATUS s = a->k.DxgkCbQueryVidPnInterface(pn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = v->pfnGetTopology(pn, &top, &ti);
    if (!NT_SUCCESS(s))
        return s;
    s = ti->pfnAcquireFirstPathInfo(top, &path);
    if (s == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(s))
        return s;
    D3DKMDT_VIDPN_PRESENT_PATH copy = *path;
    ti->pfnReleasePathInfo(top, path);
    if (copy.VidPnSourceId != 0 || copy.VidPnTargetId != 0)
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    if (q->EnumPivotType != D3DKMDT_EPT_VIDPNSOURCE) {
        s = source_modes(a, v, pn);
        trace("SourceModes", s);
        if (!NT_SUCCESS(s))
            return s;
    }
    if (q->EnumPivotType != D3DKMDT_EPT_VIDPNTARGET) {
        s = target_modes(a, v, pn);
        trace("TargetModes", s);
        if (!NT_SUCCESS(s))
            return s;
    }
    BOOLEAN change = FALSE;
    if (q->EnumPivotType != D3DKMDT_EPT_SCALING &&
        copy.ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
        copy.ContentTransformation.ScalingSupport =
            (D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT){.Identity = 1};
        change = TRUE;
    }
    if (q->EnumPivotType != D3DKMDT_EPT_ROTATION &&
        copy.ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
        copy.ContentTransformation.RotationSupport =
            (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT){.Identity = 1};
        change = TRUE;
    }
    if (change)
        s = ti->pfnUpdatePathSupportInfo(top, &copy);
    trace("SupportInfo", s);
    return s;
}

static void dispi(ADAPTER *a, UINT index, USHORT value) {
    WRITE_REGISTER_USHORT(a->regs + 0x280 + index, value);
}
static void scanout(ADAPTER *a) {
    UINT w = a->cur_w ? a->cur_w : (a->pref_w ? a->pref_w : G7_DEFAULT_W);
    UINT stride = a->cur_stride ? a->cur_stride : g7_primary_stride(w);
    UINT stride_px = stride / 4u;
    UINT pixels = a->offset / 4u;
    USHORT y = (USHORT)(pixels / stride_px);
    USHORT x = (USHORT)(pixels % stride_px);
    // Clear X_OFFSET before updating Y_OFFSET so no intermediate (x, y) pair
    // can exceed VRAM bounds, while keeping offset 0 identical to (0, 0).
    dispi(a, 8, 0);
    dispi(a, 9, y);
    if (x)
        dispi(a, 8, x);
    if (a->disp_present && a->regs) {
        G7_DISP_WRITE(a, G7_DISP_REG_PRI_PITCH, stride);
        G7_DISP_WRITE(a, G7_DISP_REG_PRI_OFFSET, a->offset & ~63u);
    }
}
#ifdef G7_LAB_TRIANGLE
static BOOLEAN g7_aperture_mapped(const ADAPTER *a, UINT64 off, SIZE_T bytes) {
    if (off < APERTURE_BASE || off > (UINT64)APERTURE_BASE + APERTURE_BYTES)
        return FALSE;
    UINT64 rel = off - APERTURE_BASE;
    if (bytes > APERTURE_BYTES - rel)
        return FALSE;
    if (!bytes)
        return TRUE;
    UINT first = (UINT)(rel >> PAGE_SHIFT);
    UINT last = (UINT)((rel + bytes - 1u) >> PAGE_SHIFT);
    for (UINT p = first; p <= last; p++)
        if (!a->aperture[p])
            return FALSE;
    return TRUE;
}
static void g7_aperture_copy_out(const ADAPTER *a, UINT64 off, PUCHAR dst, SIZE_T bytes) {
    UINT64 rel = off - APERTURE_BASE;
    SIZE_T done = 0;
    while (done < bytes) {
        UINT64 cur = rel + done;
        UINT page = (UINT)(cur >> PAGE_SHIFT);
        SIZE_T page_off = (SIZE_T)(cur & (PAGE_SIZE - 1u));
        SIZE_T chunk = PAGE_SIZE - page_off;
        if (chunk > bytes - done)
            chunk = bytes - done;
        RtlCopyMemory(dst + done, a->aperture[page] + page_off, chunk);
        done += chunk;
    }
}
static void g7_aperture_copy_in(ADAPTER *a, UINT64 off, const UCHAR *src, SIZE_T bytes) {
    UINT64 rel = off - APERTURE_BASE;
    SIZE_T done = 0;
    while (done < bytes) {
        UINT64 cur = rel + done;
        UINT page = (UINT)(cur >> PAGE_SHIFT);
        SIZE_T page_off = (SIZE_T)(cur & (PAGE_SIZE - 1u));
        SIZE_T chunk = PAGE_SIZE - page_off;
        if (chunk > bytes - done)
            chunk = bytes - done;
        RtlCopyMemory(a->aperture[page] + page_off, src + done, chunk);
        done += chunk;
    }
}
static void g7_aperture_copy_within(ADAPTER *a, UINT64 dst_off, UINT64 src_off, SIZE_T bytes) {
    if (!bytes || dst_off == src_off)
        return;
    UINT64 dst_rel = dst_off - APERTURE_BASE;
    UINT64 src_rel = src_off - APERTURE_BASE;
    if (dst_rel < src_rel || dst_rel >= src_rel + bytes) {
        SIZE_T done = 0;
        while (done < bytes) {
            UINT64 s_cur = src_rel + done;
            UINT64 d_cur = dst_rel + done;
            SIZE_T s_off = (SIZE_T)(s_cur & (PAGE_SIZE - 1u));
            SIZE_T d_off = (SIZE_T)(d_cur & (PAGE_SIZE - 1u));
            SIZE_T chunk = bytes - done;
            if (chunk > PAGE_SIZE - s_off)
                chunk = PAGE_SIZE - s_off;
            if (chunk > PAGE_SIZE - d_off)
                chunk = PAGE_SIZE - d_off;
            RtlMoveMemory(a->aperture[(UINT)(d_cur >> PAGE_SHIFT)] + d_off,
                          a->aperture[(UINT)(s_cur >> PAGE_SHIFT)] + s_off, chunk);
            done += chunk;
        }
    } else {
        SIZE_T rem = bytes;
        while (rem) {
            UINT64 s_end = src_rel + rem;
            UINT64 d_end = dst_rel + rem;
            SIZE_T s_in = (SIZE_T)(s_end & (PAGE_SIZE - 1u));
            SIZE_T d_in = (SIZE_T)(d_end & (PAGE_SIZE - 1u));
            if (!s_in)
                s_in = PAGE_SIZE;
            if (!d_in)
                d_in = PAGE_SIZE;
            SIZE_T chunk = rem;
            if (chunk > s_in)
                chunk = s_in;
            if (chunk > d_in)
                chunk = d_in;
            rem -= chunk;
            UINT64 s_cur = src_rel + rem;
            UINT64 d_cur = dst_rel + rem;
            RtlMoveMemory(
                a->aperture[(UINT)(d_cur >> PAGE_SHIFT)] + (SIZE_T)(d_cur & (PAGE_SIZE - 1u)),
                a->aperture[(UINT)(s_cur >> PAGE_SHIFT)] + (SIZE_T)(s_cur & (PAGE_SIZE - 1u)),
                chunk);
        }
    }
}
static void g7_aperture_fill(ADAPTER *a, UINT64 off, SIZE_T bytes, ULONG pattern) {
    UINT64 rel = off - APERTURE_BASE;
    SIZE_T done = 0;
    while (done < bytes) {
        UINT64 cur = rel + done;
        UINT page = (UINT)(cur >> PAGE_SHIFT);
        SIZE_T page_off = (SIZE_T)(cur & (PAGE_SIZE - 1u));
        SIZE_T chunk = PAGE_SIZE - page_off;
        if (chunk > bytes - done)
            chunk = bytes - done;
        ULONG *p = (ULONG *)(a->aperture[page] + page_off);
        for (SIZE_T i = 0; i < chunk / 4u; i++)
            p[i] = pattern;
        done += chunk;
    }
}
static NTSTATUS g7_scanout_aperture(ADAPTER *a, UINT seg2_off) {
    UINT w = a->cur_w ? a->cur_w : (a->pref_w ? a->pref_w : G7_DEFAULT_W);
    UINT h = a->cur_h ? a->cur_h : (a->pref_h ? a->pref_h : G7_DEFAULT_H);
    SIZE_T row_bytes = (SIZE_T)(a->cur_stride ? a->cur_stride : g7_primary_stride(w));
    SIZE_T frame_bytes = row_bytes * (SIZE_T)h;
    if (!a->fb || frame_bytes > a->bytes)
        return STATUS_INVALID_PARAMETER;
    if (!g7_aperture_mapped(a, (UINT64)seg2_off, frame_bytes))
        return STATUS_INVALID_PARAMETER;
    for (UINT y = 0; y < h; y++) {
        SIZE_T row_off = (SIZE_T)y * row_bytes;
        g7_aperture_copy_out(a, (UINT64)seg2_off + row_off, a->fb + row_off, row_bytes);
    }
    KeMemoryBarrier();
    a->offset = 0;
    if (a->mode && a->regs)
        scanout(a);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}
#endif
static NTSTATUS G7CommitVidPn(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_COMMITVIDPN_CONST q) {
    ADAPTER *a = ctx;
    trace("Commit", q->AffectedVidPnSourceId);
    if (!a->regs)
        return STATUS_DEVICE_NOT_READY;
    const DXGK_VIDPN_INTERFACE *v;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *i;
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    D3DKMDT_HVIDPN pn = q->hFunctionalVidPn;
    UINT commit_w = 0u, commit_h = 0u;
    UINT commit_hz = a->max_hz ? a->max_hz : 60u;
    NTSTATUS s = a->k.DxgkCbQueryVidPnInterface(pn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(s))
        return s;
    s = v->pfnAcquireSourceModeSet(pn, 0, &set, &i);
    if (!NT_SUCCESS(s))
        return s;
    s = i->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(s) && pinned) {
        const D3DKMDT_GRAPHICS_RENDERING_FORMAT *f = &pinned->Format.Graphics;
        if (pinned->Type != D3DKMDT_RMT_GRAPHICS ||
            f->PixelFormat != D3DDDIFMT_A8R8G8B8 ||
            f->Stride != g7_primary_stride(f->PrimSurfSize.cx) ||
            g7_find_mode(a, f->PrimSurfSize.cx, f->PrimSurfSize.cy) < 0)
            s = STATUS_INVALID_PARAMETER;
        else {
            commit_w = f->PrimSurfSize.cx;
            commit_h = f->PrimSurfSize.cy;
        }
        i->pfnReleaseModeInfo(set, pinned);
    }
    v->pfnReleaseSourceModeSet(pn, set);
    trace("CommitPinned", s);
    if (!NT_SUCCESS(s))
        return s;
    if (pinned) {
        const DXGK_VIDPNTARGETMODESET_INTERFACE *tmi;
        D3DKMDT_HVIDPNTARGETMODESET tset;
        if (NT_SUCCESS(v->pfnAcquireTargetModeSet(pn, 0, &tset, &tmi))) {
            const D3DKMDT_VIDPN_TARGET_MODE *tm = NULL;
            if (NT_SUCCESS(tmi->pfnAcquirePinnedModeInfo(tset, &tm)) && tm) {
                UINT tw = tm->VideoSignalInfo.ActiveSize.cx;
                UINT th = tm->VideoSignalInfo.ActiveSize.cy;
                UINT thz = g7_signal_hz(&tm->VideoSignalInfo, commit_hz);
                if (tw != commit_w || th != commit_h || !g7_hz_valid(a, thz))
                    s = STATUS_INVALID_PARAMETER;
                else
                    commit_hz = thz;
                tmi->pfnReleaseModeInfo(tset, tm);
            }
            v->pfnReleaseTargetModeSet(pn, tset);
        }
        if (!NT_SUCCESS(s))
            return s;
    }
    a->mode = pinned != NULL && !q->Flags.PathPoweredOff;
    if (a->mode) {
        g7_set_active_mode(a, commit_w, commit_h, commit_hz);
        UINT commit_stride = g7_primary_stride(commit_w);
        if (a->irq && a->max_hz > 60u) {
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)((PUCHAR)a->regs + G7_WDDM_REG_REFRESH_HZ), commit_hz);
        }
        if ((UINT64)a->offset + (UINT64)commit_stride * (UINT64)commit_h > (UINT64)a->bytes)
            a->offset = 0u;
        dispi(a, 4, 0);
        dispi(a, 1, (USHORT)commit_w);
        dispi(a, 2, (USHORT)commit_h);
        dispi(a, 3, 32);
        dispi(a, 4, 0xc1);
        dispi(a, 6, (USHORT)(commit_stride / 4u));
        scanout(a);
    }
    if (a->hw_cursor) {
        KIRQL old_irql;
        KeAcquireSpinLock(&a->cur_lock, &old_irql);
        g7_cur_sync_visibility_locked(a);
        KeReleaseSpinLock(&a->cur_lock, old_irql);
    }
    return STATUS_SUCCESS;
}
static NTSTATUS G7SetVidPnSourceAddress(IN_CONST_HANDLE ctx,
                                        IN_CONST_PDXGKARG_SETVIDPNSOURCEADDRESS q) {
    ADAPTER *a = ctx;
    trace("Address", q->PrimaryAddress.LowPart);
    trace("Segment", q->PrimarySegment);
    if (q->VidPnSourceId != 0)
        return STATUS_INVALID_PARAMETER;
    if (!q->hAllocation)
        return STATUS_SUCCESS;
#ifdef G7_LAB_TRIANGLE
    /* FlipOnVSyncMmIo=1 allows dxgkrnl to invoke SetVidPnSourceAddress at DIRQL,
     * where acquiring accel2d_lock/render3d_lock inside sync_read() would deadlock.
     * Segment 1 primaries flush via SYNC_AFTER (or zero-copy scanout without
     * redundant SYNC_TO_CPU readback), and Segment 2 flips flush at DISPATCH_LEVEL
     * before g7_scanout_aperture() copies from guest CPU RAM. */
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        const UINT32 *hdr_p = (const UINT32 *)q->hAllocation;
        /* G7_ALLOC starts with 32-byte SURFACE followed by magic + surf_id. */
        if (hdr_p[8] == 0x41323747u) {
            if (a->render3d)
                (void)g7_3d_sync_read(a, hdr_p[9], NULL);
            if (a->accel2d &&
                !(q->PrimarySegment == 1 &&
                  (a->accel2d_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u))
                (void)g7_2d_sync_read(a, hdr_p[9]);
        }
    }
    if (q->PrimarySegment == 2) {
        if (q->PrimaryAddress.HighPart)
            return STATUS_INVALID_PARAMETER;
        NTSTATUS s = g7_scanout_aperture(a, q->PrimaryAddress.LowPart);
        if (!NT_SUCCESS(s))
            return s;
        a->vsync_addr = q->PrimaryAddress.LowPart;
        return STATUS_SUCCESS;
    }
#endif
    UINT cw = a->cur_w ? a->cur_w : (a->pref_w ? a->pref_w : G7_DEFAULT_W);
    UINT ch = a->cur_h ? a->cur_h : (a->pref_h ? a->pref_h : G7_DEFAULT_H);
    UINT stride = a->cur_stride ? a->cur_stride : g7_primary_stride(cw);
    UINT stride_px = stride / 4u;
    UINT frame_bytes = stride * ch;
    if (q->PrimarySegment != 1 || q->PrimaryAddress.HighPart ||
        (q->PrimaryAddress.LowPart & 3u) || frame_bytes > a->bytes ||
        q->PrimaryAddress.LowPart > a->bytes - frame_bytes ||
        (q->PrimaryAddress.LowPart / 4u) / stride_px > 0xFFFFu)
        return STATUS_INVALID_PARAMETER;
    a->offset = q->PrimaryAddress.LowPart;
    if (a->mode && a->regs)
        scanout(a);
#ifdef G7_LAB_TRIANGLE
    a->vsync_addr = q->PrimaryAddress.LowPart;
#endif
    return STATUS_SUCCESS;
}
static NTSTATUS G7SetVidPnSourceVisibility(IN_CONST_HANDLE ctx,
                                           IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY q) {
    ADAPTER *a = ctx;
    trace("Visible", q->Visible);
    if (q->VidPnSourceId != 0 && q->VidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_INVALID_PARAMETER;
    a->visible = q->Visible;
    if (a->hw_cursor) {
        KIRQL old_irql;
        KeAcquireSpinLock(&a->cur_lock, &old_irql);
        g7_cur_sync_visibility_locked(a);
        KeReleaseSpinLock(&a->cur_lock, old_irql);
    }
    return STATUS_SUCCESS;
}
static NTSTATUS
G7UpdateActiveVidPnPresentPath(IN_CONST_HANDLE ctx,
                               IN_CONST_PDXGKARG_UPDATEACTIVEVIDPNPRESENTPATH_CONST q) {
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = ctx;
    if (!a || !q)
        return STATUS_INVALID_PARAMETER;
    trace("UpdatePath", q->VidPnPresentPathInfo.VidPnTargetId);
    if (q->VidPnPresentPathInfo.VidPnTargetId != 0)
        return STATUS_INVALID_PARAMETER;
    const D3DKMDT_GAMMA_RAMP *gr = &q->VidPnPresentPathInfo.GammaRamp;
    switch (gr->Type) {
    case D3DDDI_GAMMARAMP_UNINITIALIZED:
        return STATUS_SUCCESS;
    case D3DDDI_GAMMARAMP_DEFAULT:
        a->has_gamma = FALSE;
        RtlZeroMemory(&a->gamma, sizeof(a->gamma));
        return STATUS_SUCCESS;
    case D3DDDI_GAMMARAMP_RGB256x3x16:
        if (gr->DataSize != sizeof(D3DDDI_GAMMA_RAMP_RGB256x3x16) || !gr->Data.pRgb256x3x16)
            return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(&a->gamma, gr->Data.pRgb256x3x16, sizeof(a->gamma));
        a->has_gamma = TRUE;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
#else
    trace("UpdatePath", q->VidPnPresentPathInfo.VidPnTargetId);
    return q->VidPnPresentPathInfo.VidPnTargetId == 0 ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
#endif
}
