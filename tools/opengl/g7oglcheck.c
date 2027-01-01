/* SPDX-License-Identifier: MIT
 * Glass7 Windows Vista/7/8.1 x64 Live OpenGL ICD E2E Probe (G7OGLCHECK.EXE).
 *
 * Freestanding C11 PE32+ AMD64 console verifier (OS=6.00, Subsys=6.00, zero CRT).
 * Static imports strictly limited to Windows Vista+ inbox KERNEL32, USER32, GDI32.
 * Dynamically loads %SystemRoot%\System32\opengl32.dll to verify real Windows ICD
 * loading (opengl32.dll -> dxgkrnl.sys -> g7ogl.dll), pixel-format negotiation,
 * renderer identity ("Glass7 ..." vs Microsoft "GDI Generic" fallback), triangle
 * rasterization, depth occlusion, and GL_RGBA / GL_BGRA_EXT / GL_DEPTH_COMPONENT
 * glReadPixels readback.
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

#include <stddef.h>
#include <stdint.h>
#include <windows.h>

/* ---- Minimal OpenGL 1.1 / EXT_bgra ABI definitions (zero external GL headers) ---- */

typedef uint32_t GLenum;
typedef uint8_t  GLboolean;
typedef uint32_t GLbitfield;
typedef int32_t  GLint;
typedef int32_t  GLsizei;
typedef uint8_t  GLubyte;
typedef float    GLfloat;
typedef float    GLclampf;
typedef double   GLclampd;
typedef void     GLvoid;

#define G7_GL_FALSE                 0u
#define G7_GL_TRUE                  1u
#define G7_GL_NO_ERROR              0u
#define G7_GL_TRIANGLES             0x0004u
#define G7_GL_DEPTH_BUFFER_BIT      0x00000100u
#define G7_GL_COLOR_BUFFER_BIT      0x00004000u
#define G7_GL_LESS                  0x0201u
#define G7_GL_CULL_FACE             0x0B44u
#define G7_GL_LIGHTING              0x0B50u
#define G7_GL_DEPTH_TEST            0x0B71u
#define G7_GL_BLEND                 0x0BE2u
#define G7_GL_SCISSOR_TEST          0x0C11u
#define G7_GL_PACK_ALIGNMENT        0x0D05u
#define G7_GL_TEXTURE_2D            0x0DE1u
#define G7_GL_UNSIGNED_BYTE         0x1401u
#define G7_GL_FLOAT                 0x1406u
#define G7_GL_MODELVIEW             0x1700u
#define G7_GL_PROJECTION            0x1701u
#define G7_GL_DEPTH_COMPONENT       0x1902u
#define G7_GL_RGBA                  0x1908u
#define G7_GL_BGRA_EXT              0x80E1u
#define G7_GL_VENDOR                0x1F00u
#define G7_GL_RENDERER              0x1F01u
#define G7_GL_VERSION               0x1F02u

#define G7_WIN_W                    128u
#define G7_WIN_H                    128u
#define G7_NPIX                     (G7_WIN_W * G7_WIN_H)

/* Expected clear color (asymmetric RGB so channel swap or all-zero stands out). */
#define G7_BG_R                     0x10u
#define G7_BG_G                     0x20u
#define G7_BG_B                     0x40u

/* Sample coordinates in OpenGL bottom-left origin (128x128). */
#define G7_PT_BG_X                  8u
#define G7_PT_BG_Y                  8u
#define G7_PT_FRONT_X               40u
#define G7_PT_FRONT_Y               34u
#define G7_PT_OCC_X                 64u
#define G7_PT_OCC_Y                 56u
#define G7_PT_BACK_X                36u
#define G7_PT_BACK_Y                98u

typedef HGLRC (WINAPI *PFN_wglCreateContext)(HDC);
typedef BOOL  (WINAPI *PFN_wglDeleteContext)(HGLRC);
typedef BOOL  (WINAPI *PFN_wglMakeCurrent)(HDC, HGLRC);
typedef const GLubyte *(WINAPI *PFN_glGetString)(GLenum);
typedef GLenum (WINAPI *PFN_glGetError)(void);
typedef void  (WINAPI *PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void  (WINAPI *PFN_glMatrixMode)(GLenum);
typedef void  (WINAPI *PFN_glLoadIdentity)(void);
typedef void  (WINAPI *PFN_glEnable)(GLenum);
typedef void  (WINAPI *PFN_glDisable)(GLenum);
typedef void  (WINAPI *PFN_glDepthFunc)(GLenum);
typedef void  (WINAPI *PFN_glDepthMask)(GLboolean);
typedef void  (WINAPI *PFN_glClearColor)(GLclampf, GLclampf, GLclampf, GLclampf);
typedef void  (WINAPI *PFN_glClearDepth)(GLclampd);
typedef void  (WINAPI *PFN_glClear)(GLbitfield);
typedef void  (WINAPI *PFN_glBegin)(GLenum);
typedef void  (WINAPI *PFN_glEnd)(void);
typedef void  (WINAPI *PFN_glColor3ub)(GLubyte, GLubyte, GLubyte);
typedef void  (WINAPI *PFN_glVertex3f)(GLfloat, GLfloat, GLfloat);
typedef void  (WINAPI *PFN_glPixelStorei)(GLenum, GLint);
typedef void  (WINAPI *PFN_glFinish)(void);
typedef void  (WINAPI *PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei,
                                         GLenum, GLenum, GLvoid *);

typedef struct {
    PFN_wglCreateContext wglCreateContext;
    PFN_wglDeleteContext wglDeleteContext;
    PFN_wglMakeCurrent   wglMakeCurrent;
    PFN_glGetString      glGetString;
    PFN_glGetError       glGetError;
    PFN_glViewport       glViewport;
    PFN_glMatrixMode     glMatrixMode;
    PFN_glLoadIdentity   glLoadIdentity;
    PFN_glEnable         glEnable;
    PFN_glDisable        glDisable;
    PFN_glDepthFunc      glDepthFunc;
    PFN_glDepthMask      glDepthMask;
    PFN_glClearColor     glClearColor;
    PFN_glClearDepth     glClearDepth;
    PFN_glClear          glClear;
    PFN_glBegin          glBegin;
    PFN_glEnd            glEnd;
    PFN_glColor3ub       glColor3ub;
    PFN_glVertex3f       glVertex3f;
    PFN_glPixelStorei    glPixelStorei;
    PFN_glFinish         glFinish;
    PFN_glReadPixels     glReadPixels;
} GlApi;

/* Static .bss readback and formatting buffers avoid stack probes (___chkstk_ms). */
static uint8_t g_rgba_buf[G7_NPIX * 4u];
static uint8_t g_bgra_buf[G7_NPIX * 4u];
static float   g_depth_buf[G7_NPIX];
static char    g_sys_dll_path[MAX_PATH + 32];
static char    g_out_buf[1024];

static HANDLE  g_stdout = INVALID_HANDLE_VALUE;

/* ---- Freestanding memory & string primitives ---- */

void *memset(void *dst, int val, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = (uint8_t)val;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void zero_mem(void *dst, size_t n) {
    (void)memset(dst, 0, n);
}

static char ascii_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c;
}

static int str_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    while (*prefix != '\0') {
        if (*s != *prefix) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static int str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || *needle == '\0') return 0;
    for (size_t i = 0; hay[i] != '\0'; ++i) {
        size_t j = 0;
        while (needle[j] != '\0' && hay[i + j] != '\0' &&
               ascii_lower(hay[i + j]) == ascii_lower(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') return 1;
    }
    return 0;
}

/* ---- Minimal ASCII line builder ---- */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} OutBuf;

static void ob_init(OutBuf *o) {
    o->buf = g_out_buf;
    o->cap = sizeof(g_out_buf);
    o->len = 0u;
}

static void ob_ch(OutBuf *o, char c) {
    if (o->len + 1u < o->cap)
        o->buf[o->len++] = c;
}

static void ob_str(OutBuf *o, const char *s) {
    if (!s) s = "<null>";
    while (*s != '\0') {
        char c = *s++;
        if (c == '\r' || c == '\n') c = ' ';
        ob_ch(o, c);
    }
}

static void ob_u32(OutBuf *o, uint32_t v) {
    char tmp[16];
    size_t n = 0u;
    if (v == 0u) {
        ob_ch(o, '0');
        return;
    }
    while (v != 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u)
        ob_ch(o, tmp[--n]);
}

static void ob_i32(OutBuf *o, int32_t v) {
    if (v < 0) {
        ob_ch(o, '-');
        uint32_t mag = (uint32_t)(-(v + 1)) + 1u;
        ob_u32(o, mag);
    } else {
        ob_u32(o, (uint32_t)v);
    }
}

static void ob_hex_n(OutBuf *o, uint32_t v, unsigned digits) {
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned i = digits; i > 0u; --i) {
        unsigned shift = (i - 1u) * 4u;
        ob_ch(o, hex[(v >> shift) & 0xFu]);
    }
}

static void ob_hex32(OutBuf *o, uint32_t v) {
    ob_str(o, "0x");
    ob_hex_n(o, v, 8u);
}

static void ob_rgba_hex(OutBuf *o, const uint8_t px[4]) {
    ob_hex_n(o, px[0], 2u);
    ob_hex_n(o, px[1], 2u);
    ob_hex_n(o, px[2], 2u);
    ob_hex_n(o, px[3], 2u);
}

static void ob_flush_line(OutBuf *o) {
    ob_ch(o, '\r');
    ob_ch(o, '\n');
    if (g_stdout != INVALID_HANDLE_VALUE && g_stdout != NULL) {
        DWORD written = 0u;
        (void)WriteFile(g_stdout, o->buf, (DWORD)o->len, &written, NULL);
    }
}

static void log_fail_line(const char *reason, uint32_t detail) {
    OutBuf o;
    ob_init(&o);
    ob_str(&o, "[G7OGL] result=FAIL reason=");
    ob_str(&o, reason);
    if (detail != 0u) {
        ob_str(&o, " err=");
        ob_hex32(&o, detail);
    }
    ob_flush_line(&o);
}

/* ---- Win32 window proc & dynamic loader ---- */

static LRESULT CALLBACK g7_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static int resolve_proc(HMODULE mod, const char *name, void *out_fn) {
    FARPROC fp = GetProcAddress(mod, name);
    if (!fp) return 0;
    (void)memcpy(out_fn, &fp, sizeof(fp));
    return 1;
}

static HMODULE load_system_opengl32(void) {
    UINT n = GetSystemDirectoryA(g_sys_dll_path, MAX_PATH);
    if (n == 0u || n >= MAX_PATH)
        return NULL;
    static const char suffix[] = "\\opengl32.dll";
    size_t pos = (size_t)n;
    if (pos > 0u && g_sys_dll_path[pos - 1u] == '\\')
        pos--;
    for (size_t i = 0u; i < sizeof(suffix); ++i)
        g_sys_dll_path[pos + i] = suffix[i];
    return LoadLibraryA(g_sys_dll_path);
}

static int load_gl_api(HMODULE mod, GlApi *api, const char **missing_out) {
    zero_mem(api, sizeof(*api));
    struct {
        const char *name;
        void       *dst;
    } syms[] = {
        { "wglCreateContext", &api->wglCreateContext },
        { "wglDeleteContext", &api->wglDeleteContext },
        { "wglMakeCurrent",   &api->wglMakeCurrent   },
        { "glGetString",      &api->glGetString      },
        { "glGetError",       &api->glGetError       },
        { "glViewport",       &api->glViewport       },
        { "glMatrixMode",     &api->glMatrixMode     },
        { "glLoadIdentity",   &api->glLoadIdentity   },
        { "glEnable",         &api->glEnable         },
        { "glDisable",        &api->glDisable        },
        { "glDepthFunc",      &api->glDepthFunc      },
        { "glDepthMask",      &api->glDepthMask      },
        { "glClearColor",     &api->glClearColor     },
        { "glClearDepth",     &api->glClearDepth     },
        { "glClear",          &api->glClear          },
        { "glBegin",          &api->glBegin          },
        { "glEnd",            &api->glEnd            },
        { "glColor3ub",       &api->glColor3ub       },
        { "glVertex3f",       &api->glVertex3f       },
        { "glPixelStorei",    &api->glPixelStorei    },
        { "glFinish",         &api->glFinish         },
        { "glReadPixels",     &api->glReadPixels     },
    };
    for (size_t i = 0u; i < sizeof(syms) / sizeof(syms[0]); ++i) {
        if (!resolve_proc(mod, syms[i].name, syms[i].dst)) {
            *missing_out = syms[i].name;
            return 0;
        }
    }
    return 1;
}

/* ---- Pixel & depth validation helpers ---- */

static int ch_near(uint8_t actual, uint8_t expected, uint8_t tol) {
    uint8_t diff = (actual >= expected) ? (uint8_t)(actual - expected)
                                        : (uint8_t)(expected - actual);
    return diff <= tol;
}

static int rgb_near(const uint8_t px[4], uint8_t r, uint8_t g, uint8_t b, uint8_t tol) {
    return ch_near(px[0], r, tol) &&
           ch_near(px[1], g, tol) &&
           ch_near(px[2], b, tol);
}

static const uint8_t *rgba_at(uint32_t x, uint32_t y) {
    return &g_rgba_buf[((size_t)y * G7_WIN_W + (size_t)x) * 4u];
}

static float depth_at(uint32_t x, uint32_t y) {
    return g_depth_buf[(size_t)y * G7_WIN_W + (size_t)x];
}

static int32_t depth_to_milli(float d) {
    if (d < -10.0f) return -9999;
    if (d >  10.0f) return  9999;
    float scaled = d * 1000.0f;
    return (scaled >= 0.0f) ? (int32_t)(scaled + 0.5f) : (int32_t)(scaled - 0.5f);
}

/* ---- Entry point ---- */

void __attribute__((noreturn)) entry(void) {
    static const char cls_name[] = "G7OglCheckWndClass";
    HINSTANCE hinst = GetModuleHandleA(NULL);
    HMODULE h_ogl = NULL;
    ATOM cls_atom = 0u;
    HWND hwnd = NULL;
    HDC hdc = NULL;
    HGLRC hglrc = NULL;
    GlApi gl;
    int gl_loaded = 0;
    int failed = 0;
    const char *fail_reason = "unknown";
    uint32_t fail_detail = 0u;

    g_stdout = GetStdHandle(STD_OUTPUT_HANDLE);

    /* 1. Dynamically load System32\opengl32.dll and resolve required exports. */
    h_ogl = load_system_opengl32();
    if (!h_ogl) {
        fail_reason = "load_opengl32_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    const char *missing_sym = NULL;
    if (!load_gl_api(h_ogl, &gl, &missing_sym)) {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] missing_export=");
        ob_str(&o, missing_sym);
        ob_flush_line(&o);
        fail_reason = "missing_opengl32_export";
        failed = 1;
        goto cleanup;
    }
    gl_loaded = 1;

    /* 2. Create visible 128x128 client-area Win32 window with CS_OWNDC. */
    WNDCLASSA wc;
    zero_mem(&wc, sizeof(wc));
    wc.style         = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = g7_wnd_proc;
    wc.hInstance     = hinst;
    wc.lpszClassName = cls_name;
    cls_atom = RegisterClassA(&wc);
    if (!cls_atom) {
        fail_reason = "register_class_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    hwnd = CreateWindowExA(
        0u,
        cls_name,
        "G7OGLCHECK",
        WS_POPUP | WS_VISIBLE,
        32, 32, (int)G7_WIN_W, (int)G7_WIN_H,
        NULL, NULL, hinst, NULL
    );
    if (!hwnd) {
        fail_reason = "create_window_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    (void)ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    (void)UpdateWindow(hwnd);
    for (int i = 0; i < 16; ++i) {
        MSG msg;
        if (!PeekMessageA(&msg, hwnd, 0u, 0u, PM_REMOVE))
            break;
        (void)TranslateMessage(&msg);
        (void)DispatchMessageA(&msg);
    }

    RECT cli;
    zero_mem(&cli, sizeof(cli));
    if (!GetClientRect(hwnd, &cli) ||
        (cli.right - cli.left) != (LONG)G7_WIN_W ||
        (cli.bottom - cli.top) != (LONG)G7_WIN_H) {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] client_rect w=");
        ob_i32(&o, (int32_t)(cli.right - cli.left));
        ob_str(&o, " h=");
        ob_i32(&o, (int32_t)(cli.bottom - cli.top));
        ob_flush_line(&o);
        fail_reason = "client_rect_mismatch";
        failed = 1;
        goto cleanup;
    }

    hdc = GetDC(hwnd);
    if (!hdc) {
        fail_reason = "get_dc_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    /* 3. Negotiate 32-bit RGBA + 24-bit depth pixel format. */
    PIXELFORMATDESCRIPTOR req_pfd;
    zero_mem(&req_pfd, sizeof(req_pfd));
    req_pfd.nSize        = (WORD)sizeof(PIXELFORMATDESCRIPTOR);
    req_pfd.nVersion     = 1u;
    req_pfd.dwFlags      = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    req_pfd.iPixelType   = PFD_TYPE_RGBA;
    req_pfd.cColorBits   = 32u;
    req_pfd.cDepthBits   = 24u;
    req_pfd.cStencilBits = 8u;
    req_pfd.iLayerType   = PFD_MAIN_PLANE;

    int pf = ChoosePixelFormat(hdc, &req_pfd);
    if (pf <= 0) {
        fail_reason = "choose_pixel_format_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    PIXELFORMATDESCRIPTOR act_pfd;
    zero_mem(&act_pfd, sizeof(act_pfd));
    int max_pf = DescribePixelFormat(hdc, pf, (UINT)sizeof(act_pfd), &act_pfd);
    int pfd_generic = (((act_pfd.dwFlags & PFD_GENERIC_FORMAT) != 0u) &&
                       ((act_pfd.dwFlags & PFD_GENERIC_ACCELERATED) == 0u)) ? 1 : 0;

    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] pfd pf=");
        ob_i32(&o, pf);
        ob_str(&o, " max_pf=");
        ob_i32(&o, max_pf);
        ob_str(&o, " flags=");
        ob_hex32(&o, (uint32_t)act_pfd.dwFlags);
        ob_str(&o, " color=");
        ob_u32(&o, act_pfd.cColorBits);
        ob_str(&o, " depth=");
        ob_u32(&o, act_pfd.cDepthBits);
        ob_str(&o, " stencil=");
        ob_u32(&o, act_pfd.cStencilBits);
        ob_str(&o, " generic=");
        ob_u32(&o, (uint32_t)pfd_generic);
        ob_flush_line(&o);
    }

    if (max_pf <= 0) {
        fail_reason = "describe_pixel_format_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }
    if (act_pfd.cColorBits < 24u || act_pfd.cDepthBits < 24u) {
        fail_reason = "pixel_format_insufficient_bits";
        failed = 1;
        goto cleanup;
    }
    if (!SetPixelFormat(hdc, pf, &req_pfd)) {
        fail_reason = "set_pixel_format_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    /* 4. Create OpenGL context and bind it current. */
    hglrc = gl.wglCreateContext(hdc);
    if (!hglrc) {
        fail_reason = "wgl_create_context_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }
    if (!gl.wglMakeCurrent(hdc, hglrc)) {
        fail_reason = "wgl_make_current_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
        goto cleanup;
    }

    /* 5. Verify ICD identity and reject Microsoft GDI Generic fallback. */
    int g7ogl_loaded = (GetModuleHandleA("g7ogl.dll") != NULL) ? 1 : 0;
    const char *vendor   = (const char *)gl.glGetString(G7_GL_VENDOR);
    const char *renderer = (const char *)gl.glGetString(G7_GL_RENDERER);
    const char *version  = (const char *)gl.glGetString(G7_GL_VERSION);

    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] vendor=");
        ob_str(&o, vendor);
        ob_str(&o, " renderer=");
        ob_str(&o, renderer);
        ob_str(&o, " version=");
        ob_str(&o, version);
        ob_str(&o, " g7ogl_mod=");
        ob_u32(&o, (uint32_t)g7ogl_loaded);
        ob_flush_line(&o);
    }

    if (!renderer || str_contains_ci(renderer, "GDI Generic") ||
        str_contains_ci(renderer, "Microsoft") || pfd_generic) {
        fail_reason = "gdi_generic_fallback";
        failed = 1;
        goto cleanup;
    }
    if (!str_starts_with(renderer, "Glass7 ")) {
        fail_reason = "unexpected_renderer";
        failed = 1;
        goto cleanup;
    }
    if (!vendor || !version) {
        fail_reason = "null_gl_string";
        failed = 1;
        goto cleanup;
    }

    /* 6. Render clear + front red triangle (z=-0.5) + back green triangle (z=+0.5). */
    gl.glViewport(0, 0, (GLsizei)G7_WIN_W, (GLsizei)G7_WIN_H);
    gl.glMatrixMode(G7_GL_PROJECTION);
    gl.glLoadIdentity();
    gl.glMatrixMode(G7_GL_MODELVIEW);
    gl.glLoadIdentity();

    gl.glDisable(G7_GL_CULL_FACE);
    gl.glDisable(G7_GL_LIGHTING);
    gl.glDisable(G7_GL_BLEND);
    gl.glDisable(G7_GL_TEXTURE_2D);
    gl.glDisable(G7_GL_SCISSOR_TEST);

    gl.glEnable(G7_GL_DEPTH_TEST);
    gl.glDepthFunc(G7_GL_LESS);
    gl.glDepthMask(G7_GL_TRUE);

    gl.glClearColor(
        (GLfloat)G7_BG_R / 255.0f,
        (GLfloat)G7_BG_G / 255.0f,
        (GLfloat)G7_BG_B / 255.0f,
        1.0f
    );
    gl.glClearDepth(1.0);
    gl.glClear(G7_GL_COLOR_BUFFER_BIT | G7_GL_DEPTH_BUFFER_BIT);

    /* Triangle 1: front RED at NDC z = -0.5 -> window depth 0.25. */
    gl.glBegin(G7_GL_TRIANGLES);
    gl.glColor3ub(255u, 0u, 0u);
    gl.glVertex3f(-0.6f, -0.6f, -0.5f);
    gl.glVertex3f( 0.6f, -0.6f, -0.5f);
    gl.glVertex3f( 0.0f,  0.6f, -0.5f);
    gl.glEnd();

    /* Triangle 2: back GREEN at NDC z = +0.5 -> window depth 0.75.
     * Drawn AFTER Triangle 1: occluded at (64,56), visible at (36,98). */
    gl.glBegin(G7_GL_TRIANGLES);
    gl.glColor3ub(0u, 255u, 0u);
    gl.glVertex3f(-0.8f,  0.8f,  0.5f);
    gl.glVertex3f( 0.8f,  0.8f,  0.5f);
    gl.glVertex3f( 0.0f, -0.8f,  0.5f);
    gl.glEnd();

    gl.glFinish();

    /* 7. Pre-poison readback buffers and read back RGBA, BGRA_EXT, and DEPTH. */
    (void)memset(g_rgba_buf, 0xAA, sizeof(g_rgba_buf));
    (void)memset(g_bgra_buf, 0x55, sizeof(g_bgra_buf));
    for (size_t i = 0u; i < G7_NPIX; ++i)
        g_depth_buf[i] = -1.0f;

    gl.glPixelStorei(G7_GL_PACK_ALIGNMENT, 4);
    gl.glReadPixels(0, 0, (GLsizei)G7_WIN_W, (GLsizei)G7_WIN_H,
                    G7_GL_RGBA, G7_GL_UNSIGNED_BYTE, g_rgba_buf);
    gl.glReadPixels(0, 0, (GLsizei)G7_WIN_W, (GLsizei)G7_WIN_H,
                    G7_GL_BGRA_EXT, G7_GL_UNSIGNED_BYTE, g_bgra_buf);
    gl.glReadPixels(0, 0, (GLsizei)G7_WIN_W, (GLsizei)G7_WIN_H,
                    G7_GL_DEPTH_COMPONENT, G7_GL_FLOAT, g_depth_buf);

    GLenum gl_err = gl.glGetError();
    BOOL swap_ok = SwapBuffers(hdc);

    /* 8. Verify non-zero pixels, RGBA/BGRA channel parity, probe colors, and depth. */
    uint32_t nonzero_px = 0u;
    uint32_t nonbg_px = 0u;
    uint32_t bgra_mismatch = 0u;
    for (size_t i = 0u; i < G7_NPIX; ++i) {
        const uint8_t *r = &g_rgba_buf[i * 4u];
        const uint8_t *b = &g_bgra_buf[i * 4u];
        if ((r[0] | r[1] | r[2]) != 0u)
            nonzero_px++;
        if (!rgb_near(r, G7_BG_R, G7_BG_G, G7_BG_B, 2u))
            nonbg_px++;
        if (b[0] != r[2] || b[1] != r[1] || b[2] != r[0] || b[3] != r[3])
            bgra_mismatch++;
    }

    const uint8_t *px_bg    = rgba_at(G7_PT_BG_X,    G7_PT_BG_Y);
    const uint8_t *px_front = rgba_at(G7_PT_FRONT_X, G7_PT_FRONT_Y);
    const uint8_t *px_occ   = rgba_at(G7_PT_OCC_X,   G7_PT_OCC_Y);
    const uint8_t *px_back  = rgba_at(G7_PT_BACK_X,  G7_PT_BACK_Y);

    float d_bg    = depth_at(G7_PT_BG_X,    G7_PT_BG_Y);
    float d_front = depth_at(G7_PT_FRONT_X, G7_PT_FRONT_Y);
    float d_occ   = depth_at(G7_PT_OCC_X,   G7_PT_OCC_Y);
    float d_back  = depth_at(G7_PT_BACK_X,  G7_PT_BACK_Y);

    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] readback gl_err=");
        ob_hex32(&o, gl_err);
        ob_str(&o, " swap_ok=");
        ob_u32(&o, swap_ok ? 1u : 0u);
        ob_str(&o, " nonzero_px=");
        ob_u32(&o, nonzero_px);
        ob_str(&o, " nonbg_px=");
        ob_u32(&o, nonbg_px);
        ob_str(&o, " bgra_mismatch=");
        ob_u32(&o, bgra_mismatch);
        ob_flush_line(&o);
    }
    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] px bg=");
        ob_rgba_hex(&o, px_bg);
        ob_str(&o, " front=");
        ob_rgba_hex(&o, px_front);
        ob_str(&o, " occluded=");
        ob_rgba_hex(&o, px_occ);
        ob_str(&o, " back=");
        ob_rgba_hex(&o, px_back);
        ob_flush_line(&o);
    }
    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] depth_milli bg=");
        ob_i32(&o, depth_to_milli(d_bg));
        ob_str(&o, " front=");
        ob_i32(&o, depth_to_milli(d_front));
        ob_str(&o, " occluded=");
        ob_i32(&o, depth_to_milli(d_occ));
        ob_str(&o, " back=");
        ob_i32(&o, depth_to_milli(d_back));
        ob_flush_line(&o);
    }

    if (gl_err != G7_GL_NO_ERROR) {
        fail_reason = "gl_error";
        fail_detail = gl_err;
        failed = 1;
    } else if (!swap_ok) {
        fail_reason = "swap_buffers_failed";
        fail_detail = (uint32_t)GetLastError();
        failed = 1;
    } else if (nonzero_px < G7_NPIX || nonbg_px < 1000u) {
        fail_reason = "insufficient_rendered_pixels";
        failed = 1;
    } else if (bgra_mismatch != 0u) {
        fail_reason = "bgra_rgba_mismatch";
        fail_detail = bgra_mismatch;
        failed = 1;
    } else if (!rgb_near(px_bg, G7_BG_R, G7_BG_G, G7_BG_B, 2u)) {
        fail_reason = "bg_color_mismatch";
        failed = 1;
    } else if (!rgb_near(px_front, 255u, 0u, 0u, 2u)) {
        fail_reason = "front_tri_color_mismatch";
        failed = 1;
    } else if (!rgb_near(px_occ, 255u, 0u, 0u, 2u)) {
        fail_reason = "depth_occlusion_failed";
        failed = 1;
    } else if (!rgb_near(px_back, 0u, 255u, 0u, 2u)) {
        fail_reason = "back_tri_color_mismatch";
        failed = 1;
    } else if (!(d_bg >= 0.95f && d_bg <= 1.01f &&
                 d_front >= 0.20f && d_front <= 0.30f &&
                 d_occ >= 0.20f && d_occ <= 0.30f &&
                 d_back >= 0.70f && d_back <= 0.80f &&
                 d_front < d_back && d_back < d_bg)) {
        fail_reason = "depth_readback_mismatch";
        failed = 1;
    }

cleanup:;
    int cleanup_ok = 1;
    if (hglrc && gl_loaded) {
        if (!gl.wglMakeCurrent(NULL, NULL))
            cleanup_ok = 0;
        if (!gl.wglDeleteContext(hglrc))
            cleanup_ok = 0;
        hglrc = NULL;
    }
    if (hdc && hwnd) {
        if (!ReleaseDC(hwnd, hdc))
            cleanup_ok = 0;
        hdc = NULL;
    }
    if (hwnd) {
        if (!DestroyWindow(hwnd))
            cleanup_ok = 0;
        hwnd = NULL;
    }
    if (cls_atom) {
        if (!UnregisterClassA(cls_name, hinst))
            cleanup_ok = 0;
        cls_atom = 0u;
    }
    if (h_ogl) {
        (void)FreeLibrary(h_ogl);
        h_ogl = NULL;
    }

    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] cleanup ok=");
        ob_u32(&o, (uint32_t)cleanup_ok);
        ob_flush_line(&o);
    }

    if (!failed && !cleanup_ok) {
        failed = 1;
        fail_reason = "cleanup_failed";
    }

    if (failed) {
        log_fail_line(fail_reason, fail_detail);
        ExitProcess(1u);
    }

    {
        OutBuf o;
        ob_init(&o);
        ob_str(&o, "[G7OGL] result=PASS");
        ob_flush_line(&o);
    }
    ExitProcess(0u);
}
