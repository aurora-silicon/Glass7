/* SPDX-License-Identifier: MIT
 * Freestanding x64 CPU affinity, display resolution, and GDI memory-bitmap
 * diagnostic for Windows Vista SP2 through Windows 8.1 (NT 6.0 - 6.3).
 *
 * Emits fixed, privacy-safe fields to direct COM1 and attached STDOUT.
 * Never reads screen pixels, claims hardware acceleration, or logs identifiers.
 */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

__declspec(dllimport) LONG NTAPI RtlGetVersion(OSVERSIONINFOW *);

#define CPU_TOTAL_BUDGET_MS     10000u
#define CPU_PER_CORE_TIMEOUT_MS 2000u

#define WORK_SEED               0x4737574Bu
#define WORK_BLOCKS             16u
#define WORK_STEPS              256u
#define WORK_EXPECTED_SAMPLES   (WORK_BLOCKS + 2u)
#define WORK_EXPECTED_DIGEST    0x88FF77F5B0EFA3E1ULL

#define GDI_W                   64
#define GDI_H                   64
#define GDI_BG_RGB              RGB(0x10, 0x20, 0x30)
#define GDI_BOX_RGB             RGB(0xC0, 0x40, 0x20)
#define GDI_LINE_RGB            RGB(0x20, 0xD0, 0x60)
#define GDI_BG_DIB              0x00102030u
#define GDI_BOX_DIB             0x00C04020u
#define GDI_LINE_DIB            0x0020D060u

typedef struct {
    DWORD target_cpu;
    volatile DWORD seed;
    volatile LONG cancel;
    volatile LONG done;
    volatile DWORD first_cpu;
    volatile DWORD last_cpu;
    volatile DWORD samples;
    volatile DWORD mismatch;
    volatile ULONGLONG digest;
} CORE_JOB;

typedef struct {
    DWORD_PTR sys_mask;
    DWORD_PTR proc_mask;
    DWORD_PTR ok_mask;
    UINT sys_cpus;
    UINT proc_cpus;
    UINT verified;
    UINT mismatch;
    UINT timeout;
    UINT err;
    DWORD ms;
    int ok;
} CPU_RESULT;

typedef struct {
    DWORD fallback_bpp;
    UINT checked_px;
    UINT bad_px;
    UINT getpx_ok;
    int mem_ok;
} GDI_RESULT;

/* Static per-core slots in .bss avoid stack UAF if a timed-out worker wakes late. */
static CORE_JOB jobs[64];
static HANDLE com_port = INVALID_HANDLE_VALUE;
static HANDLE out_handle = INVALID_HANDLE_VALUE;

static void zero_bytes(void *ptr, SIZE_T n) {
    volatile BYTE *p = (volatile BYTE *)ptr;
    while (n--) *p++ = 0;
}

static UINT popcount64(DWORD_PTR mask) {
    UINT n = 0;
    while (mask) {
        mask &= (mask - 1);
        ++n;
    }
    return n;
}

static void write_sink(HANDLE *hp, const char *s, DWORD n, int owned) {
    DWORD done = 0;
    if (*hp == INVALID_HANDLE_VALUE) return;
    if (!WriteFile(*hp, s, n, &done, NULL) || done != n) {
        if (owned) CloseHandle(*hp);
        *hp = INVALID_HANDLE_VALUE;
    }
}

static void emit(const char *s) {
    DWORD n = (DWORD)lstrlenA(s);
    write_sink(&com_port, s, n, 1);
    write_sink(&out_handle, s, n, 0);
}

static int tok_eq(const char *p, const char *end, const char *lit) {
    while (p < end && *lit) {
        if (*p != *lit) return 0;
        ++p;
        ++lit;
    }
    return p == end && *lit == '\0';
}

static int has_no_com_flag(void) {
    const char *p = GetCommandLineA();
    if (!p) return 0;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '"') {
        ++p;
        while (*p && *p != '"') ++p;
        if (*p == '"') ++p;
    } else {
        while (*p && *p != ' ' && *p != '\t') ++p;
    }
    while (*p) {
        const char *start;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        start = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        if (tok_eq(start, p, "--no-com") || tok_eq(start, p, "/nocom"))
            return 1;
    }
    return 0;
}

static DWORD WINAPI core_worker(LPVOID param) {
    CORE_JOB *job = (CORE_JOB *)param;
    DWORD target = job->target_cpu;
    DWORD seed = job->seed;
    DWORD state[16];
    ULONGLONG acc = 0xCBF29CE484222325ULL;
    DWORD mismatch = 0, samples = 0, p;
    UINT i, b, s;

    p = GetCurrentProcessorNumber();
    job->first_cpu = p;
    ++samples;
    if (p != target) ++mismatch;

    for (i = 0; i < 16u; ++i)
        state[i] = seed ^ (0x9E3779B9u * (DWORD)(i + 1u));

    for (b = 0; b < WORK_BLOCKS; ++b) {
        if (job->cancel) return 2;
        if (b == (WORK_BLOCKS / 2u))
            SwitchToThread();

        p = GetCurrentProcessorNumber();
        ++samples;
        if (p != target) ++mismatch;

        for (s = 0; s < WORK_STEPS; ++s) {
            DWORD idx = s & 15u;
            DWORD v = state[idx];
            DWORD nxt = state[(idx + 5u) & 15u];
            v ^= (v << 13);
            v ^= (v >> 17);
            v ^= (v << 5);
            v = (v + nxt + (DWORD)((b << 8) | s)) * 0x45D9F3Bu;
            state[idx] = v;
            acc = ((acc << 7) | (acc >> 57)) ^
                  ((ULONGLONG)v + 0x9E3779B97F4A7C15ULL);
        }
    }

    p = GetCurrentProcessorNumber();
    job->last_cpu = p;
    ++samples;
    if (p != target) ++mismatch;

    job->samples = samples;
    job->mismatch = mismatch;
    job->digest = acc;
    MemoryBarrier();
    InterlockedExchange(&job->done, 1);
    return 0;
}

static void walk_cpus(CPU_RESULT *res) {
    ULONGLONG walk_start, walk_end, total_ms;
    DWORD_PTR prev_mask = 0;
    DWORD orig_cpu;
    UINT cpu;

    zero_bytes(res, sizeof(*res));
    walk_start = GetTickCount64();

    if (!GetProcessAffinityMask(GetCurrentProcess(), &res->proc_mask, &res->sys_mask)) {
        res->err = 1;
        return;
    }

    res->sys_cpus = popcount64(res->sys_mask);
    res->proc_cpus = popcount64(res->proc_mask);
    if (!res->proc_mask || !res->sys_mask) {
        res->err = 1;
        return;
    }

    /* Keep supervisor thread on a proven-working core while probing others. */
    orig_cpu = GetCurrentProcessorNumber();
    if (orig_cpu < 64u && (res->proc_mask & ((DWORD_PTR)1ULL << orig_cpu)))
        prev_mask = SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1ULL << orig_cpu);

    for (cpu = 0; cpu < 64u; ++cpu) {
        DWORD_PTR bit = (DWORD_PTR)1ULL << cpu;
        ULONGLONG now, elapsed;
        DWORD rem, slice, wait_rc;
        CORE_JOB *job;
        HANDLE th;

        if (!(res->proc_mask & bit)) continue;

        now = GetTickCount64();
        elapsed = (now >= walk_start) ? (now - walk_start) : 0;
        if (elapsed >= CPU_TOTAL_BUDGET_MS) {
            ++res->timeout;
            continue;
        }
        rem = (DWORD)(CPU_TOTAL_BUDGET_MS - elapsed);
        slice = rem < CPU_PER_CORE_TIMEOUT_MS ? rem : CPU_PER_CORE_TIMEOUT_MS;

        job = &jobs[cpu];
        job->target_cpu = cpu;
        job->seed = WORK_SEED;
        job->cancel = 0;
        job->done = 0;
        job->first_cpu = 0xFFFFFFFFu;
        job->last_cpu = 0xFFFFFFFFu;
        job->samples = 0;
        job->mismatch = 0;
        job->digest = 0;

        th = CreateThread(NULL, 0, core_worker, job, CREATE_SUSPENDED, NULL);
        if (!th) {
            ++res->err;
            continue;
        }
        if (!SetThreadAffinityMask(th, bit)) {
            InterlockedExchange(&job->cancel, 1);
            if (ResumeThread(th) != (DWORD)-1)
                WaitForSingleObject(th, 250);
            CloseHandle(th);
            ++res->err;
            continue;
        }
        if (ResumeThread(th) == (DWORD)-1) {
            CloseHandle(th);
            ++res->err;
            continue;
        }

        wait_rc = WaitForSingleObject(th, slice);
        if (wait_rc == WAIT_OBJECT_0) {
            DWORD ec = 1;
            BOOL ec_ok = GetExitCodeThread(th, &ec);
            CloseHandle(th);
            if (!ec_ok || ec != 0 || !job->done) {
                ++res->err;
            } else if (job->mismatch || job->first_cpu != cpu || job->last_cpu != cpu) {
                ++res->mismatch;
            } else if (job->samples != WORK_EXPECTED_SAMPLES ||
                       job->digest != WORK_EXPECTED_DIGEST) {
                ++res->err;
            } else {
                res->ok_mask |= bit;
                ++res->verified;
            }
        } else if (wait_rc == WAIT_TIMEOUT) {
            InterlockedExchange(&job->cancel, 1);
            CloseHandle(th);
            ++res->timeout;
        } else {
            InterlockedExchange(&job->cancel, 1);
            CloseHandle(th);
            ++res->err;
        }
    }

    if (prev_mask)
        SetThreadAffinityMask(GetCurrentThread(), prev_mask);

    walk_end = GetTickCount64();
    total_ms = (walk_end >= walk_start) ? (walk_end - walk_start) : 0;
    res->ms = (total_ms > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (DWORD)total_ms;
    res->ok = (res->proc_mask != 0 && res->sys_mask != 0 &&
               res->ok_mask == res->proc_mask &&
               res->mismatch == 0 && res->timeout == 0 && res->err == 0) ? 1 : 0;
}

static void check_gdi_mem(GDI_RESULT *res) {
    HDC dc = NULL;
    HBITMAP bmp = NULL;
    HGDIOBJ old_bmp = NULL, old_brush = NULL, old_pen = NULL;
    HBRUSH br_bg = NULL, br_box = NULL;
    HPEN pen = NULL;
    BITMAPINFO bmi;
    void *bits = NULL;
    RECT full;
    int draw_ok = 0;
    UINT x, y, bad = 0, getpx_ok = 0;

    zero_bytes(res, sizeof(*res));
    dc = CreateCompatibleDC(NULL);
    if (!dc) return;

    res->fallback_bpp = (DWORD)GetDeviceCaps(dc, BITSPIXEL);

    zero_bytes(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = GDI_W;
    bmi.bmiHeader.biHeight = -GDI_H;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) goto cleanup;

    old_bmp = SelectObject(dc, bmp);
    if (!old_bmp || old_bmp == HGDI_ERROR) {
        old_bmp = NULL;
        goto cleanup;
    }

    br_bg = CreateSolidBrush(GDI_BG_RGB);
    br_box = CreateSolidBrush(GDI_BOX_RGB);
    pen = CreatePen(PS_SOLID, 1, GDI_LINE_RGB);
    if (!br_bg || !br_box || !pen) goto cleanup;

    full.left = 0;
    full.top = 0;
    full.right = GDI_W;
    full.bottom = GDI_H;

    draw_ok = 1;
    if (!FillRect(dc, &full, br_bg)) draw_ok = 0;

    old_brush = SelectObject(dc, br_box);
    if (!old_brush || old_brush == HGDI_ERROR) {
        old_brush = NULL;
        draw_ok = 0;
    } else {
        if (!PatBlt(dc, 8, 8, 24, 24, PATCOPY)) draw_ok = 0;
        if (!BitBlt(dc, 36, 8, 24, 24, dc, 8, 8, SRCCOPY)) draw_ok = 0;
    }

    old_pen = SelectObject(dc, pen);
    if (!old_pen || old_pen == HGDI_ERROR) {
        old_pen = NULL;
        draw_ok = 0;
    } else {
        if (!MoveToEx(dc, 4, 48, NULL)) draw_ok = 0;
        if (!LineTo(dc, 60, 48)) draw_ok = 0;
    }

    if (!GdiFlush()) draw_ok = 0;

    {
        const DWORD *px = (const DWORD *)bits;
        for (y = 0; y < (UINT)GDI_H; ++y) {
            for (x = 0; x < (UINT)GDI_W; ++x) {
                DWORD expected = GDI_BG_DIB;
                if (y >= 8u && y < 32u &&
                    ((x >= 8u && x < 32u) || (x >= 36u && x < 60u))) {
                    expected = GDI_BOX_DIB;
                } else if (y == 48u && x >= 4u && x < 60u) {
                    expected = GDI_LINE_DIB;
                }
                if ((px[y * (UINT)GDI_W + x] & 0x00FFFFFFu) != expected)
                    ++bad;
            }
        }
        res->checked_px = (UINT)(GDI_W * GDI_H);
        res->bad_px = bad;
    }

    if (GetPixel(dc, 2, 2) == GDI_BG_RGB) ++getpx_ok;
    if (GetPixel(dc, 16, 16) == GDI_BOX_RGB) ++getpx_ok;
    if (GetPixel(dc, 44, 16) == GDI_BOX_RGB) ++getpx_ok;
    if (GetPixel(dc, 32, 48) == GDI_LINE_RGB) ++getpx_ok;
    res->getpx_ok = getpx_ok;

    res->mem_ok = (draw_ok && res->checked_px == (UINT)(GDI_W * GDI_H) &&
                   bad == 0 && getpx_ok == 4u) ? 1 : 0;

cleanup:
    if (old_pen) SelectObject(dc, old_pen);
    if (old_brush) SelectObject(dc, old_brush);
    if (old_bmp) SelectObject(dc, old_bmp);
    if (pen) DeleteObject(pen);
    if (br_box) DeleteObject(br_box);
    if (br_bg) DeleteObject(br_bg);
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
}

void entry(void) {
    char line[160];
    OSVERSIONINFOW os;
    SYSTEM_INFO sys;
    CPU_RESULT cpu;
    GDI_RESULT gdi;
    DEVMODEA dm;
    HANDLE std_out;
    int no_com, disp_w, disp_h, display_ok, pass;
    DWORD disp_bpp = 0;

    zero_bytes(&os, sizeof(os));
    os.dwOSVersionInfoSize = sizeof(os);
    if (RtlGetVersion(&os) != 0 || os.dwMajorVersion != 6 || os.dwMinorVersion > 3)
        ExitProcess(3);

    GetNativeSystemInfo(&sys);
    if (sys.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64)
        ExitProcess(3);

    no_com = has_no_com_flag();
    if (!no_com) {
        COMMTIMEOUTS limits;
        zero_bytes(&limits, sizeof(limits));
        com_port = CreateFileW(L"\\\\.\\COM1", GENERIC_WRITE, 0, NULL,
                               OPEN_EXISTING, 0, NULL);
        limits.WriteTotalTimeoutConstant = 4000;
        if (com_port != INVALID_HANDLE_VALUE && !SetCommTimeouts(com_port, &limits)) {
            CloseHandle(com_port);
            com_port = INVALID_HANDLE_VALUE;
        }
    }

    std_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (std_out != NULL && std_out != INVALID_HANDLE_VALUE) {
        DWORD ft = GetFileType(std_out);
        if (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_DISK || ft == FILE_TYPE_PIPE)
            out_handle = std_out;
    }

    wsprintfA(line, "[G7WORK] NT=6.%lu build=%lu arch=x64 cpus=%lu\r\n",
              os.dwMinorVersion, os.dwBuildNumber, sys.dwNumberOfProcessors);
    emit(line);

    walk_cpus(&cpu);
    wsprintfA(line,
              "[G7WORK] cpu_ok=%d sys_cpus=%u proc_cpus=%u verified=%u mismatch=%u timeout=%u err=%u ms=%lu\r\n",
              cpu.ok, cpu.sys_cpus, cpu.proc_cpus, cpu.verified,
              cpu.mismatch, cpu.timeout, cpu.err, cpu.ms);
    emit(line);

    wsprintfA(line,
              "[G7WORK] cpu_masks sys=%08lX%08lX proc=%08lX%08lX ok=%08lX%08lX\r\n",
              (DWORD)((ULONGLONG)cpu.sys_mask >> 32), (DWORD)cpu.sys_mask,
              (DWORD)((ULONGLONG)cpu.proc_mask >> 32), (DWORD)cpu.proc_mask,
              (DWORD)((ULONGLONG)cpu.ok_mask >> 32), (DWORD)cpu.ok_mask);
    emit(line);

    disp_w = GetSystemMetrics(SM_CXSCREEN);
    disp_h = GetSystemMetrics(SM_CYSCREEN);
    zero_bytes(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm)) {
        disp_bpp = dm.dmBitsPerPel;
        if (disp_w <= 0) disp_w = (int)dm.dmPelsWidth;
        if (disp_h <= 0) disp_h = (int)dm.dmPelsHeight;
    }

    check_gdi_mem(&gdi);
    if (disp_bpp == 0) disp_bpp = gdi.fallback_bpp;
    display_ok = (disp_w >= 640 && disp_h >= 480 && disp_bpp >= 4) ? 1 : 0;

    wsprintfA(line,
              "[G7WORK] display=%dx%d bpp=%lu display_ok=%d gdi_mem_ok=%d gdi_px=%u gdi_bad=%u gdi_getpx=%u\r\n",
              disp_w, disp_h, disp_bpp, display_ok, gdi.mem_ok,
              gdi.checked_px, gdi.bad_px, gdi.getpx_ok);
    emit(line);

    pass = (cpu.ok && display_ok && gdi.mem_ok) ? 1 : 0;
    wsprintfA(line, "[G7WORK] pass=%d\r\n", pass);
    emit(line);
    emit("[G7WORK] END\r\n");

    if (com_port != INVALID_HANDLE_VALUE) CloseHandle(com_port);
    ExitProcess(pass ? 0 : 1);
}
