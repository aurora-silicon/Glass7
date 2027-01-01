/* SPDX-License-Identifier: MIT
 * Glass7 Windows Vista/7/8.1 x64 ICH6 HDA Audio E2E Verifier (g7audio.exe).
 *
 * Freestanding C11 PE32+ AMD64 console verifier (zero CRT/UCRT dependencies,
 * custom entry point, static imports strictly against Windows 7 inbox DLLs:
 * KERNEL32, WINMM, SETUPAPI, CFGMGR32; optional dynamic OLE32 for WASAPI
 * MMDeviceEnumerator default endpoint check).
 *
 * Checks:
 *   1. PCI Intel ICH6 HDA controller (8086:2668) + HDAUDIO codec PnP status
 *   2. WASAPI / MMDevice default render endpoint state & HDA binding
 *   3. WinMM waveOut device enumeration & High Definition Audio presence
 *   4. Deterministic 440 Hz stereo 48 kHz 16-bit PCM sine playback (500 ms)
 *      verifying WOM_DONE / WHDR_DONE signaling and real-time DMA pacing
 *
 * Emits machine-parseable `G7AUDIO ...` lines on stdout.
 */

#ifndef WINVER
#define WINVER 0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <mmsystem.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <stddef.h>
#include <stdint.h>

#define G7_SAMPLE_RATE_HZ  48000u
#define G7_CHANNELS        2u
#define G7_BITS_PER_SAMPLE 16u
#define G7_TONE_FREQ_HZ    440u
#define G7_DURATION_MS     500u
#define G7_NUM_FRAMES      ((G7_SAMPLE_RATE_HZ * G7_DURATION_MS) / 1000u) /* 24000 */
#define G7_PCM_BYTES       (G7_NUM_FRAMES * G7_CHANNELS * sizeof(int16_t)) /* 96000 */
#define G7_WAIT_TIMEOUT_MS 4000u
#define G7_MIN_ELAPSED_MS  300u
#define G7_MAX_ELAPSED_MS  2500u

/* Phase step for 440.0 Hz @ 48000 Hz in 32-bit phase accumulator: round(440 * 2^32 / 48000) */
#define G7_PHASE_STEP_440HZ 39370534u

/* Exact 257-entry Q15 quarter-wave sine table for [0, pi/2] */
static const int16_t g_sin_q15[257] = {
        0,   201,   402,   603,   804,  1005,  1206,  1407,  1608,  1809,  2009,  2210,
     2410,  2611,  2811,  3012,  3212,  3412,  3612,  3811,  4011,  4210,  4410,  4609,
     4808,  5007,  5205,  5404,  5602,  5800,  5998,  6195,  6393,  6590,  6786,  6983,
     7179,  7375,  7571,  7767,  7962,  8157,  8351,  8545,  8739,  8933,  9126,  9319,
     9512,  9704,  9896, 10087, 10278, 10469, 10659, 10849, 11039, 11228, 11417, 11605,
    11793, 11980, 12167, 12353, 12539, 12725, 12910, 13094, 13279, 13462, 13645, 13828,
    14010, 14191, 14372, 14553, 14732, 14912, 15090, 15269, 15446, 15623, 15800, 15976,
    16151, 16325, 16499, 16673, 16846, 17018, 17189, 17360, 17530, 17700, 17869, 18037,
    18204, 18371, 18537, 18703, 18868, 19032, 19195, 19357, 19519, 19680, 19841, 20000,
    20159, 20317, 20475, 20631, 20787, 20942, 21096, 21250, 21403, 21554, 21705, 21856,
    22005, 22154, 22301, 22448, 22594, 22739, 22884, 23027, 23170, 23311, 23452, 23592,
    23731, 23870, 24007, 24143, 24279, 24413, 24547, 24680, 24811, 24942, 25072, 25201,
    25329, 25456, 25582, 25708, 25832, 25955, 26077, 26198, 26319, 26438, 26556, 26674,
    26790, 26905, 27019, 27133, 27245, 27356, 27466, 27575, 27683, 27790, 27896, 28001,
    28105, 28208, 28310, 28411, 28510, 28609, 28706, 28803, 28898, 28992, 29085, 29177,
    29268, 29358, 29447, 29534, 29621, 29706, 29791, 29874, 29956, 30037, 30117, 30195,
    30273, 30349, 30424, 30498, 30571, 30643, 30714, 30783, 30852, 30919, 30985, 31050,
    31113, 31176, 31237, 31297, 31356, 31414, 31470, 31526, 31580, 31633, 31685, 31736,
    31785, 31833, 31880, 31926, 31971, 32014, 32057, 32098, 32137, 32176, 32213, 32250,
    32285, 32318, 32351, 32382, 32412, 32441, 32469, 32495, 32521, 32545, 32567, 32589,
    32609, 32628, 32646, 32663, 32678, 32692, 32705, 32717, 32728, 32737, 32745, 32752,
    32757, 32761, 32765, 32766, 32767,
};

/* Static .bss buffers avoid stack probes (___chkstk_ms). */
static int16_t  g_pcm_buf[G7_NUM_FRAMES * G7_CHANNELS];
static char     g_line_buf[512];
static char     g_tmp_str[512];
static char     g_wasapi_name[128];
static char     g_wave_dev0[128];

/* ---- Freestanding memory & string helpers ---- */

static void zero_mem(void *p, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0u;
}

static void copy_mem(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
}

static char ascii_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c;
}

static int str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return 0;
    for (size_t i = 0; haystack[i] != '\0'; i++) {
        size_t j = 0;
        while (needle[j] != '\0' && haystack[i + j] != '\0' &&
               ascii_lower(haystack[i + j]) == ascii_lower(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') return 1;
    }
    return 0;
}

static int is_hda_name(const char *name) {
    if (!name || !*name) return 0;
    return str_contains_ci(name, "High Definition Audio") ||
           str_contains_ci(name, "HD Audio") ||
           str_contains_ci(name, "ALC269") ||
           str_contains_ci(name, "Realtek");
}

/* ---- Bounded line formatter & stdout emitter ---- */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} LINE_FMT;

static void fmt_init(LINE_FMT *f, char *buf, size_t cap) {
    f->buf = buf;
    f->cap = cap;
    f->len = 0;
}

static void fmt_c(LINE_FMT *f, char c) {
    if (f->len + 1 < f->cap) {
        f->buf[f->len++] = c;
    }
}

static void fmt_s(LINE_FMT *f, const char *s) {
    if (!s) return;
    while (*s) fmt_c(f, *s++);
}

static void fmt_sanitized(LINE_FMT *f, const char *s) {
    if (!s) return;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        if (c >= 0x20u && c <= 0x7Eu && c != '"') {
            fmt_c(f, (char)c);
        } else {
            fmt_c(f, ' ');
        }
    }
}

static void fmt_u32(LINE_FMT *f, uint32_t v) {
    char tmp[12];
    size_t n = 0;
    if (v == 0u) {
        fmt_c(f, '0');
        return;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) fmt_c(f, tmp[--n]);
}

static void fmt_hex(LINE_FMT *f, uint32_t v, unsigned digits) {
    static const char hex[] = "0123456789ABCDEF";
    while (digits > 0u) {
        digits--;
        fmt_c(f, hex[(v >> (digits * 4u)) & 0xFu]);
    }
}

static void fmt_flush(LINE_FMT *f) {
    fmt_c(f, '\r');
    fmt_c(f, '\n');
    DWORD written = 0;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        WriteFile(h, f->buf, (DWORD)f->len, &written, NULL);
    }
}

/* ---- Step 1: PCI ICH6 HDA & HDAUDIO PnP Enumeration ---- */

typedef struct {
    int      pci_found;
    int      pci_started;
    uint32_t pci_bus;
    uint32_t pci_dev;
    uint32_t pci_fn;
    uint32_t pci_problem;
    int      hdaudio_found;
    int      hdaudio_started;
    uint32_t hdaudio_problem;
} PNP_AUDIO_INFO;

static int get_dev_dword(HDEVINFO set, SP_DEVINFO_DATA *dev, DWORD prop, DWORD *out) {
    DWORD type = 0, bytes = 0;
    return SetupDiGetDeviceRegistryPropertyA(set, dev, prop, &type,
                                             (BYTE *)out, sizeof(*out), &bytes) &&
           type == REG_DWORD && bytes == sizeof(*out);
}

static int get_dev_multisz_match(HDEVINFO set, SP_DEVINFO_DATA *dev, const char *needle) {
    DWORD type = 0, bytes = 0;
    zero_mem(g_tmp_str, sizeof(g_tmp_str));
    if (!SetupDiGetDeviceRegistryPropertyA(set, dev, SPDRP_HARDWAREID, &type,
                                           (BYTE *)g_tmp_str, sizeof(g_tmp_str) - 2u, &bytes)) {
        return 0;
    }
    size_t pos = 0;
    while (pos < sizeof(g_tmp_str) - 1u && g_tmp_str[pos] != '\0') {
        if (str_contains_ci(g_tmp_str + pos, needle)) return 1;
        while (pos < sizeof(g_tmp_str) - 1u && g_tmp_str[pos] != '\0') pos++;
        pos++;
    }
    return 0;
}

static void check_pnp_hda(PNP_AUDIO_INFO *info) {
    zero_mem(info, sizeof(*info));

    /* 1a. Check PCI\VEN_8086&DEV_2668 */
    HDEVINFO set = SetupDiGetClassDevsA(NULL, "PCI", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA dev;
        dev.cbSize = sizeof(dev);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(set, idx, &dev); idx++) {
            if (!get_dev_multisz_match(set, &dev, "VEN_8086&DEV_2668")) continue;
            info->pci_found = 1;
            DWORD bus = 0, addr = 0;
            if (get_dev_dword(set, &dev, SPDRP_BUSNUMBER, &bus)) info->pci_bus = bus;
            if (get_dev_dword(set, &dev, SPDRP_ADDRESS, &addr)) {
                info->pci_dev = HIWORD(addr);
                info->pci_fn  = LOWORD(addr);
            }
            ULONG status = 0, problem = 0;
            if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS) {
                info->pci_started = (status & DN_STARTED) != 0 ? 1 : 0;
                info->pci_problem = (status & DN_HAS_PROBLEM) != 0 ? (uint32_t)problem : 0u;
            }
            break;
        }
        SetupDiDestroyDeviceInfoList(set);
    }

    /* 1b. Check HDAUDIO\FUNC_01 (ALC269 VEN_10EC&DEV_0269 or any started HDA codec) */
    set = SetupDiGetClassDevsA(NULL, "HDAUDIO", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA dev;
        dev.cbSize = sizeof(dev);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(set, idx, &dev); idx++) {
            if (!get_dev_multisz_match(set, &dev, "FUNC_01")) continue;
            info->hdaudio_found = 1;
            ULONG status = 0, problem = 0;
            if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS) {
                info->hdaudio_started = (status & DN_STARTED) != 0 ? 1 : 0;
                info->hdaudio_problem = (status & DN_HAS_PROBLEM) != 0 ? (uint32_t)problem : 0u;
            }
            if (get_dev_multisz_match(set, &dev, "VEN_10EC&DEV_0269")) break;
        }
        SetupDiDestroyDeviceInfoList(set);
    }
}

/* ---- Step 2: WASAPI / MMDevice Default Render Endpoint Check (dynamic ole32.dll) ---- */

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} G7_GUID;

typedef struct {
    G7_GUID  fmtid;
    uint32_t pid;
} G7_PROPERTYKEY;

typedef struct {
    uint16_t vt;
    uint16_t r1, r2, r3;
    union {
        LPWSTR pwszVal;
        uint64_t raw[2];
    } u;
} G7_PROPVARIANT;

typedef struct G7_IPropertyStore G7_IPropertyStore;
typedef struct {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(G7_IPropertyStore *, const G7_GUID *, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(G7_IPropertyStore *);
    ULONG   (STDMETHODCALLTYPE *Release)(G7_IPropertyStore *);
    HRESULT (STDMETHODCALLTYPE *GetCount)(G7_IPropertyStore *, DWORD *);
    HRESULT (STDMETHODCALLTYPE *GetAt)(G7_IPropertyStore *, DWORD, G7_PROPERTYKEY *);
    HRESULT (STDMETHODCALLTYPE *GetValue)(G7_IPropertyStore *, const G7_PROPERTYKEY *, G7_PROPVARIANT *);
} G7_IPropertyStoreVtbl;
struct G7_IPropertyStore { const G7_IPropertyStoreVtbl *lpVtbl; };

typedef struct G7_IMMDevice G7_IMMDevice;
typedef struct {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(G7_IMMDevice *, const G7_GUID *, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(G7_IMMDevice *);
    ULONG   (STDMETHODCALLTYPE *Release)(G7_IMMDevice *);
    HRESULT (STDMETHODCALLTYPE *Activate)(G7_IMMDevice *, const G7_GUID *, DWORD, void *, void **);
    HRESULT (STDMETHODCALLTYPE *OpenPropertyStore)(G7_IMMDevice *, DWORD, G7_IPropertyStore **);
    HRESULT (STDMETHODCALLTYPE *GetId)(G7_IMMDevice *, LPWSTR *);
    HRESULT (STDMETHODCALLTYPE *GetState)(G7_IMMDevice *, DWORD *);
} G7_IMMDeviceVtbl;
struct G7_IMMDevice { const G7_IMMDeviceVtbl *lpVtbl; };

typedef struct G7_IMMDeviceEnumerator G7_IMMDeviceEnumerator;
typedef struct {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(G7_IMMDeviceEnumerator *, const G7_GUID *, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(G7_IMMDeviceEnumerator *);
    ULONG   (STDMETHODCALLTYPE *Release)(G7_IMMDeviceEnumerator *);
    HRESULT (STDMETHODCALLTYPE *EnumAudioEndpoints)(G7_IMMDeviceEnumerator *, uint32_t, DWORD, void **);
    HRESULT (STDMETHODCALLTYPE *GetDefaultAudioEndpoint)(G7_IMMDeviceEnumerator *, uint32_t, uint32_t, G7_IMMDevice **);
} G7_IMMDeviceEnumeratorVtbl;
struct G7_IMMDeviceEnumerator { const G7_IMMDeviceEnumeratorVtbl *lpVtbl; };

typedef HRESULT (WINAPI *PFN_CoInitializeEx)(LPVOID, DWORD);
typedef void    (WINAPI *PFN_CoUninitialize)(void);
typedef HRESULT (WINAPI *PFN_CoCreateInstance)(const G7_GUID *, void *, DWORD, const G7_GUID *, void **);
typedef HRESULT (WINAPI *PFN_PropVariantClear)(G7_PROPVARIANT *);

static const G7_GUID G7_CLSID_MMDeviceEnumerator = {
    0xBCDE0395u, 0xE52Fu, 0x467Cu, {0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu}
};
static const G7_GUID G7_IID_IMMDeviceEnumerator = {
    0xA95664D2u, 0x9614u, 0x4F35u, {0xA7u, 0x46u, 0xDEu, 0x8Du, 0xB6u, 0x36u, 0x17u, 0xE6u}
};
static const G7_PROPERTYKEY G7_PKEY_Device_FriendlyName = {
    {0xA45C254Eu, 0xDF1Cu, 0x4EFDu, {0x80u, 0x20u, 0x67u, 0xD1u, 0x46u, 0xA8u, 0x50u, 0xE0u}},
    14u
};

typedef struct {
    int      ok;
    int      active;
    int      hda_default;
    uint32_t hr;
} WASAPI_INFO;

static void check_wasapi_default(WASAPI_INFO *info) {
    zero_mem(info, sizeof(*info));
    zero_mem(g_wasapi_name, sizeof(g_wasapi_name));

    HMODULE ole = LoadLibraryA("ole32.dll");
    if (!ole) {
        info->hr = 0x8007007Eu; /* ERROR_MOD_NOT_FOUND */
        return;
    }

    PFN_CoInitializeEx pCoInit = NULL;
    PFN_CoUninitialize pCoUninit = NULL;
    PFN_CoCreateInstance pCoCreate = NULL;
    PFN_PropVariantClear pPvClear = NULL;
    FARPROC fp;
    fp = GetProcAddress(ole, "CoInitializeEx");   copy_mem(&pCoInit, &fp, sizeof(fp));
    fp = GetProcAddress(ole, "CoUninitialize");   copy_mem(&pCoUninit, &fp, sizeof(fp));
    fp = GetProcAddress(ole, "CoCreateInstance"); copy_mem(&pCoCreate, &fp, sizeof(fp));
    fp = GetProcAddress(ole, "PropVariantClear"); copy_mem(&pPvClear, &fp, sizeof(fp));
    if (!pCoInit || !pCoUninit || !pCoCreate) {
        info->hr = 0x8007007Fu;
        FreeLibrary(ole);
        return;
    }

    HRESULT hr = pCoInit(NULL, 0x0u /* COINIT_MULTITHREADED */);
    int did_init = (hr >= 0);
    if (hr < 0 && hr != (HRESULT)0x80010106u /* RPC_E_CHANGED_MODE */) {
        info->hr = (uint32_t)hr;
        FreeLibrary(ole);
        return;
    }

    G7_IMMDeviceEnumerator *en = NULL;
    hr = pCoCreate(&G7_CLSID_MMDeviceEnumerator, NULL, 0x17u /* CLSCTX_ALL */,
                   &G7_IID_IMMDeviceEnumerator, (void **)&en);
    if (hr >= 0 && en) {
        G7_IMMDevice *dev = NULL;
        hr = en->lpVtbl->GetDefaultAudioEndpoint(en, 0u /* eRender */, 0u /* eConsole */, &dev);
        if (hr >= 0 && dev) {
            DWORD state = 0;
            if (dev->lpVtbl->GetState(dev, &state) >= 0) {
                info->active = (state == 1u /* DEVICE_STATE_ACTIVE */) ? 1 : 0;
            }
            G7_IPropertyStore *ps = NULL;
            if (dev->lpVtbl->OpenPropertyStore(dev, 0u /* STGM_READ */, &ps) >= 0 && ps) {
                G7_PROPVARIANT pv;
                zero_mem(&pv, sizeof(pv));
                if (ps->lpVtbl->GetValue(ps, &G7_PKEY_Device_FriendlyName, &pv) >= 0) {
                    if (pv.vt == 31u /* VT_LPWSTR */ && pv.u.pwszVal) {
                        size_t k = 0;
                        const WCHAR *ws = pv.u.pwszVal;
                        while (ws[k] != 0 && k + 1 < sizeof(g_wasapi_name)) {
                            g_wasapi_name[k] = (ws[k] < 128) ? (char)ws[k] : '?';
                            k++;
                        }
                        g_wasapi_name[k] = '\0';
                        info->hda_default = is_hda_name(g_wasapi_name);
                    }
                    if (pPvClear) pPvClear(&pv);
                }
                ps->lpVtbl->Release(ps);
            }
            info->ok = 1;
            dev->lpVtbl->Release(dev);
        } else {
            info->hr = (uint32_t)hr;
        }
        en->lpVtbl->Release(en);
    } else {
        info->hr = (uint32_t)hr;
    }

    if (did_init) pCoUninit();
    FreeLibrary(ole);
}

/* ---- Step 3 & 4: Deterministic 440 Hz Sine Synth & WinMM Playback ---- */

static int16_t synth_sin_q15(uint32_t phase) {
    uint32_t quad = phase >> 30;
    uint32_t pos  = (phase >> 22) & 0xFFu;
    uint32_t frac = (phase >> 8) & 0x3FFFu;
    uint32_t idx  = (quad & 1u) ? (256u - pos) : pos;
    int32_t  s0, s1, val;

    if ((quad & 1u) == 0u) {
        s0  = g_sin_q15[idx];
        s1  = g_sin_q15[idx + 1u];
        val = s0 + (((s1 - s0) * (int32_t)frac) >> 14);
    } else {
        s0  = g_sin_q15[idx];
        s1  = g_sin_q15[idx - 1u];
        val = s0 + (((s1 - s0) * (int32_t)frac) >> 14);
    }
    return (quad >= 2u) ? (int16_t)(-val) : (int16_t)val;
}

static void generate_sine_440_stereo(void) {
    uint32_t phase = 0u;
    for (uint32_t i = 0; i < G7_NUM_FRAMES; i++) {
        /* -6 dBFS amplitude (+/- 16383) to ensure zero clipping */
        int16_t s = (int16_t)(synth_sin_q15(phase) >> 1);
        g_pcm_buf[i * 2u + 0u] = s;
        g_pcm_buf[i * 2u + 1u] = s;
        phase += G7_PHASE_STEP_440HZ;
    }
}

void entry(void) {
    LINE_FMT f;
    PNP_AUDIO_INFO pnp;
    WASAPI_INFO wasapi;

    /* 1. PnP PCI ICH6 HDA & HDAUDIO codec status */
    check_pnp_hda(&pnp);
    fmt_init(&f, g_line_buf, sizeof(g_line_buf));
    fmt_s(&f, "G7AUDIO PCI_HDA found="); fmt_u32(&f, (uint32_t)pnp.pci_found);
    fmt_s(&f, " bdf=");
    fmt_hex(&f, pnp.pci_bus, 2); fmt_c(&f, ':');
    fmt_hex(&f, pnp.pci_dev, 2); fmt_c(&f, '.');
    fmt_hex(&f, pnp.pci_fn, 1);
    fmt_s(&f, " started="); fmt_u32(&f, (uint32_t)pnp.pci_started);
    fmt_s(&f, " problem="); fmt_u32(&f, pnp.pci_problem);
    fmt_s(&f, " hdaudio_found="); fmt_u32(&f, (uint32_t)pnp.hdaudio_found);
    fmt_s(&f, " hdaudio_started="); fmt_u32(&f, (uint32_t)pnp.hdaudio_started);
    fmt_s(&f, " hdaudio_problem="); fmt_u32(&f, pnp.hdaudio_problem);
    fmt_flush(&f);

    /* 2. WASAPI / MMDevice default render check */
    check_wasapi_default(&wasapi);
    fmt_init(&f, g_line_buf, sizeof(g_line_buf));
    fmt_s(&f, "G7AUDIO WASAPI ok="); fmt_u32(&f, (uint32_t)wasapi.ok);
    fmt_s(&f, " active="); fmt_u32(&f, (uint32_t)wasapi.active);
    fmt_s(&f, " hda_default="); fmt_u32(&f, (uint32_t)wasapi.hda_default);
    fmt_s(&f, " hr=0x"); fmt_hex(&f, wasapi.hr, 8);
    fmt_s(&f, " name=\""); fmt_sanitized(&f, g_wasapi_name); fmt_c(&f, '"');
    fmt_flush(&f);

    /* 3. WinMM waveOut enumeration */
    UINT ndevs = waveOutGetNumDevs();
    int wave_hda_found = 0;
    int wave_default_hda = 0;
    zero_mem(g_wave_dev0, sizeof(g_wave_dev0));

    for (UINT i = 0; i < ndevs; i++) {
        WAVEOUTCAPSA caps;
        zero_mem(&caps, sizeof(caps));
        if (waveOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            int match = is_hda_name(caps.szPname);
            if (match) wave_hda_found = 1;
            if (i == 0u) {
                wave_default_hda = match;
                size_t k = 0;
                while (caps.szPname[k] != '\0' && k + 1 < sizeof(g_wave_dev0)) {
                    g_wave_dev0[k] = caps.szPname[k];
                    k++;
                }
                g_wave_dev0[k] = '\0';
            }
        }
    }

    fmt_init(&f, g_line_buf, sizeof(g_line_buf));
    fmt_s(&f, "G7AUDIO WAVEOUT devs="); fmt_u32(&f, (uint32_t)ndevs);
    fmt_s(&f, " default_hda="); fmt_u32(&f, (uint32_t)wave_default_hda);
    fmt_s(&f, " any_hda="); fmt_u32(&f, (uint32_t)wave_hda_found);
    fmt_s(&f, " dev0=\""); fmt_sanitized(&f, g_wave_dev0); fmt_c(&f, '"');
    fmt_flush(&f);

    /* 4. Play 440 Hz stereo 48 kHz 16-bit sine for 500 ms and verify WOM_DONE timing */
    generate_sine_440_stereo();

    WAVEFORMATEX wfx;
    zero_mem(&wfx, sizeof(wfx));
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = (WORD)G7_CHANNELS;
    wfx.nSamplesPerSec  = G7_SAMPLE_RATE_HZ;
    wfx.wBitsPerSample  = (WORD)G7_BITS_PER_SAMPLE;
    wfx.nBlockAlign     = (WORD)((G7_CHANNELS * G7_BITS_PER_SAMPLE) / 8u);
    wfx.nAvgBytesPerSec = G7_SAMPLE_RATE_HZ * wfx.nBlockAlign;

    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    HWAVEOUT hwo = NULL;
    MMRESULT mm_open = MMSYSERR_ERROR;
    MMRESULT mm_prep = MMSYSERR_ERROR;
    MMRESULT mm_write = MMSYSERR_ERROR;
    int play_done = 0;
    int timing_ok = 0;
    uint32_t elapsed_ms = 0;

    if (ev != NULL && ndevs > 0u) {
        mm_open = waveOutOpen(&hwo, WAVE_MAPPER, &wfx, (DWORD_PTR)ev, 0, CALLBACK_EVENT);
        if (mm_open == MMSYSERR_NOERROR && hwo != NULL) {
            WAVEHDR hdr;
            zero_mem(&hdr, sizeof(hdr));
            hdr.lpData = (LPSTR)g_pcm_buf;
            hdr.dwBufferLength = (DWORD)G7_PCM_BYTES;

            mm_prep = waveOutPrepareHeader(hwo, &hdr, sizeof(hdr));
            if (mm_prep == MMSYSERR_NOERROR) {
                ResetEvent(ev);
                DWORD t0 = GetTickCount();
                mm_write = waveOutWrite(hwo, &hdr, sizeof(hdr));
                if (mm_write == MMSYSERR_NOERROR) {
                    for (;;) {
                        DWORD now = GetTickCount();
                        elapsed_ms = (uint32_t)(now - t0);
                        if ((hdr.dwFlags & WHDR_DONE) != 0u) {
                            play_done = 1;
                            break;
                        }
                        if (elapsed_ms >= G7_WAIT_TIMEOUT_MS) {
                            break;
                        }
                        DWORD rem = G7_WAIT_TIMEOUT_MS - elapsed_ms;
                        DWORD wr = WaitForSingleObject(ev, rem);
                        elapsed_ms = (uint32_t)(GetTickCount() - t0);
                        if ((hdr.dwFlags & WHDR_DONE) != 0u) {
                            play_done = 1;
                            break;
                        }
                        if (wr == WAIT_TIMEOUT || wr == WAIT_FAILED) {
                            break;
                        }
                    }
                    timing_ok = (play_done &&
                                 elapsed_ms >= G7_MIN_ELAPSED_MS &&
                                 elapsed_ms <= G7_MAX_ELAPSED_MS) ? 1 : 0;
                }
                if (!play_done) {
                    waveOutReset(hwo);
                }
                waveOutUnprepareHeader(hwo, &hdr, sizeof(hdr));
            }
            waveOutClose(hwo);
        }
    }
    if (ev != NULL) {
        CloseHandle(ev);
    }

    int play_ok = (mm_open == MMSYSERR_NOERROR && mm_prep == MMSYSERR_NOERROR &&
                   mm_write == MMSYSERR_NOERROR && play_done && timing_ok) ? 1 : 0;

    fmt_init(&f, g_line_buf, sizeof(g_line_buf));
    fmt_s(&f, "G7AUDIO PLAY ok="); fmt_u32(&f, (uint32_t)play_ok);
    fmt_s(&f, " rate="); fmt_u32(&f, G7_SAMPLE_RATE_HZ);
    fmt_s(&f, " ch="); fmt_u32(&f, G7_CHANNELS);
    fmt_s(&f, " bits="); fmt_u32(&f, G7_BITS_PER_SAMPLE);
    fmt_s(&f, " freq="); fmt_u32(&f, G7_TONE_FREQ_HZ);
    fmt_s(&f, " frames="); fmt_u32(&f, G7_NUM_FRAMES);
    fmt_s(&f, " elapsed_ms="); fmt_u32(&f, elapsed_ms);
    fmt_s(&f, " done="); fmt_u32(&f, (uint32_t)play_done);
    fmt_s(&f, " timing_ok="); fmt_u32(&f, (uint32_t)timing_ok);
    fmt_s(&f, " mm_open="); fmt_u32(&f, (uint32_t)mm_open);
    fmt_s(&f, " mm_write="); fmt_u32(&f, (uint32_t)mm_write);
    fmt_flush(&f);

    /* Final verdict: require ICH6 HDA started + HDA endpoint bound & default + timed playback OK */
    int hda_bound = (pnp.pci_found && pnp.pci_started && pnp.pci_problem == 0u &&
                     pnp.hdaudio_found && pnp.hdaudio_started && pnp.hdaudio_problem == 0u) ? 1 : 0;
    int endpoint_ok = (ndevs > 0u && (wave_default_hda || (wasapi.ok && wasapi.active && wasapi.hda_default))) ? 1 : 0;
    int pass = (hda_bound && endpoint_ok && play_ok) ? 1 : 0;

    fmt_init(&f, g_line_buf, sizeof(g_line_buf));
    if (pass) {
        fmt_s(&f, "G7AUDIO RESULT PASS");
    } else {
        fmt_s(&f, "G7AUDIO RESULT FAIL reason=");
        if (!hda_bound) fmt_s(&f, "hda_pnp");
        else if (!endpoint_ok) fmt_s(&f, "endpoint_not_hda_default");
        else if (!play_done) fmt_s(&f, "wom_done_timeout");
        else if (!timing_ok) fmt_s(&f, "timing_out_of_range");
        else fmt_s(&f, "waveout_error");
    }
    fmt_flush(&f);

    ExitProcess(pass ? 0u : 1u);
}
