/* SPDX-License-Identifier: MIT
 * Freestanding x64 opt-in interactive input verifier for Windows Vista SP2
 * through Windows 8.1 (NT 6.0 - 6.3), focused on Windows 7 SP1 x64 runs.
 *
 * Displays a visible, high-contrast foreground Win32 window and checks real
 * foreground window messages for:
 *   1. Space key press + release (WM_KEYDOWN non-repeat + WM_KEYUP, VK_SPACE)
 *   2. Pointer movement (WM_MOUSEMOVE after startup settle + anchor)
 *   3. Left-button drag and release inside the client area
 *   4. Two-finger vertical scrolling in both directions (WM_MOUSEWHEEL)
 *
 * Safety & privacy contract:
 * - No global input hooks, no Raw Input, no SetCapture, no GetAsyncKeyState.
 * - No simulated input (no SendInput / mouse_event / keybd_event).
 * - Never logs typed characters, non-Space keys, pointer coordinates, or paths.
 * - Never activates, loads, stops, or unloads drivers or modifies system state.
 * - Emits only fixed 7-bit ASCII milestone/status lines to direct COM1 and
 *   attached STDOUT.
 */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define SCROLL_TARGET (2 * WHEEL_DELTA)

__declspec(dllimport) LONG NTAPI RtlGetVersion(OSVERSIONINFOW *);

#define TIMEOUT_SEC             150u
#define MOVE_PX                 32u
#define DRAG_PX                 16
#define HOLD_MS                 1000u
#define MOVE_SETTLE_MS          300u
#define MOVE_MIN_EVENTS         3u

#define TIMER_TICK_ID           1u
#define TIMER_PERIOD_MS         250u

#define EXIT_OK                 0u
#define EXIT_TIMEOUT            1u
#define EXIT_UNSUPPORTED        3u
#define EXIT_CLOSED             4u
#define EXIT_INIT_ERROR         5u

enum {
    REASON_NONE = 0,
    REASON_OK = 1,
    REASON_TIMEOUT = 2,
    REASON_CLOSED = 3,
    REASON_INIT_ERROR = 4
};

typedef struct {
    HWND hwnd;
    HFONT font_title;
    HFONT font_head;
    HFONT font_body;
    HFONT font_badge;
    int owns_title;
    int owns_head;
    int owns_body;
    int owns_badge;

    ULONGLONG start_tick;
    ULONGLONG deadline_tick;
    ULONGLONG pass_tick;
    DWORD pass_elapsed_ms;
    DWORD end_elapsed_ms;
    DWORD last_shown_sec;

    int ready_armed;
    int has_focus;
    int closing;
    int all_passed;
    int reason;

    int key_down_seen;
    int key_passed;

    int anchor_set;
    int anchor_x;
    int anchor_y;
    int last_x;
    int last_y;
    DWORD move_events;
    ULONGLONG max_dist_sq;
    DWORD last_shown_px;
    DWORD last_shown_ev;
    int move_passed;

    int click_down_seen;
    int click_passed;
    int press_x, press_y, drag_x, drag_y;
    int drag_steps;
    int dragged;
    int drag_passed;

    int wheel_up, wheel_down;
} APP_STATE;

static APP_STATE g;
static HANDLE com_port = INVALID_HANDLE_VALUE;
static HANDLE out_handle = INVALID_HANDLE_VALUE;

static const WCHAR WND_CLASS_NAME[] = L"Glass7InputVerifierWnd";
static const WCHAR WND_TITLE_TEXT[] = L"Glass7 Input Verification";

static void zero_bytes(void *ptr, SIZE_T n) {
    volatile BYTE *p = (volatile BYTE *)ptr;
    while (n--) *p++ = 0;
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

static DWORD elapsed_u32(ULONGLONG start, ULONGLONG now) {
    ULONGLONG diff = (now >= start) ? (now - start) : 0ULL;
    return (diff > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (DWORD)diff;
}

static DWORD isqrt64_clamped(ULONGLONG v, DWORD cap) {
    DWORD lo = 0, hi = cap;
    if (v >= (ULONGLONG)cap * (ULONGLONG)cap) return cap;
    while (lo < hi) {
        DWORD mid = lo + ((hi - lo + 1u) >> 1);
        if ((ULONGLONG)mid * (ULONGLONG)mid <= v)
            lo = mid;
        else
            hi = mid - 1u;
    }
    return lo;
}

static int lparam_x(LPARAM lp) {
    return (int)(short)LOWORD(lp);
}

static int lparam_y(LPARAM lp) {
    return (int)(short)HIWORD(lp);
}

static HFONT make_font(int px_height, int weight, int *owned) {
    HFONT f = CreateFontA(-px_height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                          ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                          "Segoe UI");
    if (f) {
        *owned = 1;
        return f;
    }
    *owned = 0;
    return (HFONT)GetStockObject(DEFAULT_GUI_FONT);
}

static void init_fonts(void) {
    g.font_title = make_font(23, FW_BOLD, &g.owns_title);
    g.font_head = make_font(18, FW_BOLD, &g.owns_head);
    g.font_body = make_font(15, FW_NORMAL, &g.owns_body);
    g.font_badge = make_font(14, FW_BOLD, &g.owns_badge);
}

static void free_fonts(void) {
    if (g.owns_title && g.font_title) DeleteObject(g.font_title);
    if (g.owns_head && g.font_head) DeleteObject(g.font_head);
    if (g.owns_body && g.font_body) DeleteObject(g.font_body);
    if (g.owns_badge && g.font_badge) DeleteObject(g.font_badge);
    g.font_title = g.font_head = g.font_body = g.font_badge = NULL;
    g.owns_title = g.owns_head = g.owns_body = g.owns_badge = 0;
}

static void fill_solid(HDC dc, const RECT *r, COLORREF color) {
    HBRUSH br = CreateSolidBrush(color);
    if (!br) return;
    FillRect(dc, r, br);
    DeleteObject(br);
}

static void frame_solid(HDC dc, const RECT *r, COLORREF color, int thick) {
    HBRUSH br = CreateSolidBrush(color);
    RECT cur;
    int i;
    if (!br) return;
    cur.left = r->left;
    cur.top = r->top;
    cur.right = r->right;
    cur.bottom = r->bottom;
    for (i = 0; i < thick; ++i) {
        if (cur.left >= cur.right || cur.top >= cur.bottom) break;
        FrameRect(dc, &cur, br);
        ++cur.left;
        ++cur.top;
        --cur.right;
        --cur.bottom;
    }
    DeleteObject(br);
}

static int gdi_obj_ok(HGDIOBJ obj) {
    return obj != NULL && obj != (HGDIOBJ)(INT_PTR)-1;
}

static void draw_text_box(HDC dc, HFONT font, COLORREF color,
                          const RECT *r, const char *text, UINT flags) {
    HGDIOBJ old_font = NULL;
    RECT copy;
    copy.left = r->left;
    copy.top = r->top;
    copy.right = r->right;
    copy.bottom = r->bottom;
    if (font) old_font = SelectObject(dc, font);
    SetTextColor(dc, color);
    DrawTextA(dc, text, -1, &copy, flags);
    if (gdi_obj_ok(old_font)) SelectObject(dc, old_font);
}

static void draw_card(HDC dc, const RECT *card,
                      COLORREF bg, COLORREF border, int border_px,
                      COLORREF badge_bg, COLORREF badge_fg, const char *badge_txt,
                      const char *title, const char *detail, COLORREF detail_fg,
                      int show_bar, DWORD bar_cur, DWORD bar_max) {
    RECT badge, r_title, r_detail;
    int ch = card->bottom - card->top;
    int badge_h = 34;
    int badge_y = card->top + (ch - badge_h) / 2;

    fill_solid(dc, card, bg);
    frame_solid(dc, card, border, border_px);

    badge.left = card->left + 14;
    badge.top = badge_y;
    badge.right = badge.left + 112;
    badge.bottom = badge_y + badge_h;
    fill_solid(dc, &badge, badge_bg);
    draw_text_box(dc, g.font_badge, badge_fg, &badge, badge_txt,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    r_title.left = badge.right + 16;
    r_title.right = card->right - 14;
    r_title.top = card->top + (show_bar ? 8 : 11);
    r_title.bottom = r_title.top + 24;
    draw_text_box(dc, g.font_head, RGB(255, 255, 255), &r_title, title,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    r_detail.left = r_title.left;
    r_detail.right = r_title.right;
    r_detail.top = r_title.bottom + 2;
    r_detail.bottom = r_detail.top + 20;
    draw_text_box(dc, g.font_body, detail_fg, &r_detail, detail,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    if (show_bar && bar_max > 0u) {
        RECT track, fill;
        DWORD clamped = bar_cur > bar_max ? bar_max : bar_cur;
        int track_w;
        track.left = r_title.left;
        track.right = card->right - 18;
        track.top = r_detail.bottom + 4;
        track.bottom = track.top + 8;
        if (track.bottom <= card->bottom - 6 && track.right > track.left) {
            fill_solid(dc, &track, RGB(44, 54, 72));
            track_w = track.right - track.left;
            fill.left = track.left;
            fill.top = track.top;
            fill.bottom = track.bottom;
            fill.right = track.left + (int)(((ULONGLONG)clamped * (ULONGLONG)track_w) / (ULONGLONG)bar_max);
            if (fill.right > fill.left)
                fill_solid(dc, &fill, RGB(70, 195, 255));
        }
    }
}

static int scroll_passed(void) {
    return g.wheel_up >= SCROLL_TARGET && g.wheel_down >= SCROLL_TARGET;
}

static void paint_scene(HDC dc, const RECT *rc) {
    char buf[128];
    RECT r, card;
    int w = rc->right - rc->left;
    int h = rc->bottom - rc->top;
    int pad = 18;
    int header_h = 74;
    int banner_top = header_h + 6;
    int banner_h = 30;
    int footer_h = 44;
    int cards_top = banner_top + banner_h + 10;
    int cards_bot = h - footer_h - 10;
    int gap = 10;
    int card_h;
    int req_done;
    DWORD rem_sec;

    SetBkMode(dc, TRANSPARENT);
    fill_solid(dc, rc, RGB(14, 18, 26));

    /* Header */
    r.left = 0;
    r.top = 0;
    r.right = w;
    r.bottom = header_h;
    fill_solid(dc, &r, RGB(24, 34, 52));

    r.top = header_h - 2;
    r.bottom = header_h;
    fill_solid(dc, &r, RGB(72, 164, 255));

    r.left = pad;
    r.top = 10;
    r.right = w - 190;
    r.bottom = 38;
    draw_text_box(dc, g.font_title, RGB(255, 255, 255), &r,
                  "GLASS7 INPUT VERIFICATION",
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    r.top = 40;
    r.bottom = 64;
    draw_text_box(dc, g.font_body, RGB(212, 224, 240), &r,
                  "Use the built-in keyboard and trackpad. Keep the pointer in this window.",
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    /* Top-right status pill */
    r.left = w - pad - 156;
    r.top = 18;
    r.right = w - pad;
    r.bottom = 52;
    if (g.all_passed) {
        fill_solid(dc, &r, RGB(24, 156, 68));
        draw_text_box(dc, g.font_badge, RGB(255, 255, 255), &r,
                      "ALL PASSED",
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else if (g.has_focus) {
        fill_solid(dc, &r, RGB(20, 110, 56));
        draw_text_box(dc, g.font_badge, RGB(255, 255, 255), &r,
                      "WINDOW ACTIVE",
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else {
        fill_solid(dc, &r, RGB(235, 160, 0));
        draw_text_box(dc, g.font_badge, RGB(12, 16, 22), &r,
                      "CLICK TO FOCUS",
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    /* Status / focus banner */
    r.left = pad;
    r.right = w - pad;
    r.top = banner_top;
    r.bottom = banner_top + banner_h;
    if (g.all_passed) {
        fill_solid(dc, &r, RGB(22, 138, 60));
        draw_text_box(dc, g.font_badge, RGB(255, 255, 255), &r,
                      "ALL 4 INPUT CHECKS PASSED - CLOSING...",
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else if (!g.has_focus) {
        fill_solid(dc, &r, RGB(235, 160, 0));
        draw_text_box(dc, g.font_badge, RGB(12, 16, 22), &r,
                      "WINDOW NOT FOCUSED: CLICK THIS WINDOW BEFORE PRESSING SPACE",
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else {
        fill_solid(dc, &r, RGB(24, 34, 48));
        frame_solid(dc, &r, RGB(54, 74, 102), 1);
        draw_text_box(dc, g.font_body, RGB(210, 226, 245), &r,
                      "Complete all four checks in any order. Keep the pointer inside the window.",
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    /* Four stacked cards */
    card_h = (cards_bot - cards_top - 3 * gap) / 4;
    if (card_h < 56) card_h = 56;
    card.left = pad;
    card.right = w - pad;

    /* Card 1: Space Key */
    card.top = cards_top;
    card.bottom = card.top + card_h;
    if (g.key_passed) {
        draw_card(dc, &card,
                  RGB(16, 48, 28), RGB(48, 200, 96), 2,
                  RGB(24, 156, 68), RGB(255, 255, 255), "PASS",
                  "1. Press and release SPACE",
                  "Verified: genuine Space key-down and key-up received.",
                  RGB(160, 245, 185), 0, 0u, 0u);
    } else if (g.key_down_seen) {
        draw_card(dc, &card,
                  RGB(14, 46, 60), RGB(40, 210, 255), 2,
                  RGB(40, 210, 255), RGB(10, 18, 24), "RELEASE",
                  "1. Press and release SPACE",
                  "Space key pressed - now release Spacebar to finish this check.",
                  RGB(165, 238, 255), 0, 0u, 0u);
    } else {
        draw_card(dc, &card,
                  RGB(26, 32, 44), RGB(230, 180, 40), 2,
                  RGB(230, 175, 20), RGB(12, 16, 22), "TODO",
                  "1. Press and release SPACE",
                  "Tap the Spacebar once while this window is focused.",
                  RGB(220, 228, 240), 0, 0u, 0u);
    }

    /* Card 2: Pointer Move */
    card.top = card.bottom + gap;
    card.bottom = card.top + card_h;
    if (g.move_passed) {
        draw_card(dc, &card,
                  RGB(16, 48, 28), RGB(48, 200, 96), 2,
                  RGB(24, 156, 68), RGB(255, 255, 255), "PASS",
                  "2. Move pointer across this window",
                  "Verified: intentional pointer movement received.",
                  RGB(160, 245, 185), 0, 0u, 0u);
    } else {
        DWORD dist_px = isqrt64_clamped(g.max_dist_sq, MOVE_PX);
        DWORD ev_disp = g.move_events > MOVE_MIN_EVENTS ? MOVE_MIN_EVENTS : g.move_events;
        wsprintfA(buf,
                  "Move pointer inside window  |  travel: %lu / %lu px  (steps: %lu / %u)",
                  dist_px, MOVE_PX, ev_disp, MOVE_MIN_EVENTS);
        draw_card(dc, &card,
                  RGB(26, 32, 44), RGB(230, 180, 40), 2,
                  RGB(230, 175, 20), RGB(12, 16, 22), "TODO",
                  "2. Move pointer across this window",
                  buf, RGB(220, 228, 240), 1, dist_px, MOVE_PX);
    }

    /* Card 3: Drag */
    card.top = card.bottom + gap;
    card.bottom = card.top + card_h;
    if (g.drag_passed) {
        draw_card(dc, &card,
                  RGB(16, 48, 28), RGB(48, 200, 96), 2,
                  RGB(24, 156, 68), RGB(255, 255, 255), "PASS",
                  "3. Press, drag and release",
                  "Windows received movement with the left button held, then release.",
                  RGB(160, 245, 185), 0, 0u, 0u);
    } else if (g.click_down_seen) {
        draw_card(dc, &card,
                  RGB(14, 46, 60), RGB(40, 210, 255), 2,
                  RGB(40, 210, 255), RGB(10, 18, 24), g.dragged ? "RELEASE" : "DRAG",
                  "3. Press, drag and release",
                  g.dragged ? "Release the trackpad now." : "Keep pressing and slide one finger sideways.",
                  RGB(165, 238, 255), 0, 0u, 0u);
    } else {
        draw_card(dc, &card,
                  RGB(26, 32, 44), RGB(230, 180, 40), 2,
                  RGB(230, 175, 20), RGB(12, 16, 22), "TODO",
                  "3. Press, drag and release",
                  g.click_passed ? "Click received. Try again while sliding before release." :
                  "Press down with one finger, slide it sideways, then release.",
                  RGB(220, 228, 240), 0, 0u, 0u);
    }

    /* Card 4: Count vertical wheel travel independently in each direction. */
    card.top = card.bottom + gap;
    card.bottom = card.top + card_h;
    if (scroll_passed()) {
        draw_card(dc, &card,
                  RGB(16, 48, 28), RGB(48, 200, 96), 2,
                  RGB(24, 156, 68), RGB(255, 255, 255), "PASS",
                  "4. Scroll with two fingers",
                  "Windows received vertical scrolling in both directions.",
                  RGB(160, 245, 185), 0, 0u, 0u);
    } else {
        draw_card(dc, &card,
                  RGB(26, 32, 44), RGB(230, 180, 40), 2,
                  RGB(230, 175, 20), RGB(12, 16, 22), "TODO",
                  "4. Scroll with two fingers",
                  g.wheel_up >= SCROLL_TARGET || g.wheel_down >= SCROLL_TARGET
                      ? "Now slide both fingers the other way."
                      : "Slide two fingers up and down together without clicking.",
                  RGB(220, 228, 240), 1, (DWORD)(g.wheel_up + g.wheel_down), 2 * SCROLL_TARGET);
    }

    /* Footer */
    r.left = 0;
    r.top = h - footer_h;
    r.right = w;
    r.bottom = h;
    fill_solid(dc, &r, RGB(22, 28, 40));

    r.bottom = r.top + 1;
    fill_solid(dc, &r, RGB(64, 78, 102));

    req_done = g.key_passed + g.move_passed + g.drag_passed + scroll_passed();
    if (g.all_passed) {
        rem_sec = 0u;
        wsprintfA(buf, "Passed: 4 / 4 required checks");
    } else {
        ULONGLONG now = GetTickCount64();
        if (g.ready_armed && g.deadline_tick > now)
            rem_sec = (DWORD)((g.deadline_tick - now + 999ULL) / 1000ULL);
        else if (!g.ready_armed)
            rem_sec = TIMEOUT_SEC;
        else
            rem_sec = 0u;
        wsprintfA(buf, "Progress: %d / 4 required   |   Time left: %lu s",
                  req_done, rem_sec);
    }

    r.left = pad;
    r.top = h - footer_h + 2;
    r.right = w - 210;
    r.bottom = h;
    draw_text_box(dc, g.font_badge,
                  g.all_passed ? RGB(110, 245, 145)
                               : (rem_sec <= 20u ? RGB(255, 165, 65) : RGB(240, 246, 255)),
                  &r, buf, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    r.left = w - 205;
    r.right = w - pad;
    draw_text_box(dc, g.font_body, RGB(175, 190, 210), &r,
                  "Close window to cancel",
                  DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

static void check_all_passed(HWND hwnd) {
    ULONGLONG now;
    if (g.all_passed) return;
    if (!g.key_passed || !g.move_passed || !g.drag_passed || !scroll_passed()) return;

    now = GetTickCount64();
    g.all_passed = 1;
    g.reason = REASON_OK;
    g.pass_tick = now;
    g.pass_elapsed_ms = elapsed_u32(g.start_tick, now);

    InvalidateRect(hwnd, NULL, FALSE);
}

static void handle_mouse_move(HWND hwnd, LPARAM lParam) {
    int x = lparam_x(lParam);
    int y = lparam_y(lParam);
    ULONGLONG now;

    if (g.move_passed) return;

    /* Pre-READY or startup settle window: track resting cursor position only. */
    now = GetTickCount64();
    if (!g.ready_armed || (now >= g.start_tick && (now - g.start_tick) < (ULONGLONG)MOVE_SETTLE_MS)) {
        g.anchor_x = x;
        g.anchor_y = y;
        g.last_x = x;
        g.last_y = y;
        g.anchor_set = 1;
        g.move_events = 0;
        g.max_dist_sq = 0;
        return;
    }

    /* First post-settle WM_MOUSEMOVE only anchors; never passes on 1 sample. */
    if (!g.anchor_set) {
        g.anchor_x = x;
        g.anchor_y = y;
        g.last_x = x;
        g.last_y = y;
        g.anchor_set = 1;
        return;
    }

    /* Ignore synthetic duplicate WM_MOUSEMOVE with unchanged coordinates. */
    if (x == g.last_x && y == g.last_y) return;

    g.last_x = x;
    g.last_y = y;
    if (g.move_events < 0xFFFFFFFFu) ++g.move_events;

    {
        LONGLONG dx = (LONGLONG)x - (LONGLONG)g.anchor_x;
        LONGLONG dy = (LONGLONG)y - (LONGLONG)g.anchor_y;
        ULONGLONG dist_sq = (ULONGLONG)(dx * dx + dy * dy);
        ULONGLONG req_sq = (ULONGLONG)MOVE_PX * (ULONGLONG)MOVE_PX;
        DWORD shown_px, shown_ev;

        if (dist_sq > g.max_dist_sq) g.max_dist_sq = dist_sq;

        if (g.move_events >= MOVE_MIN_EVENTS && g.max_dist_sq >= req_sq) {
            g.move_passed = 1;
            emit("[G7INPUT] MOVE_OK\r\n");
            InvalidateRect(hwnd, NULL, FALSE);
            check_all_passed(hwnd);
            return;
        }

        shown_px = isqrt64_clamped(g.max_dist_sq, MOVE_PX);
        shown_ev = g.move_events > MOVE_MIN_EVENTS ? MOVE_MIN_EVENTS : g.move_events;
        if (shown_px != g.last_shown_px || shown_ev != g.last_shown_ev) {
            g.last_shown_px = shown_px;
            g.last_shown_ev = shown_ev;
            InvalidateRect(hwnd, NULL, FALSE);
        }
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        int w, h;
        GetClientRect(hwnd, &rc);
        w = rc.right - rc.left;
        h = rc.bottom - rc.top;
        if (hdc && w > 0 && h > 0) {
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = mem ? CreateCompatibleBitmap(hdc, w, h) : NULL;
            if (mem && bmp) {
                HGDIOBJ old_bmp = SelectObject(mem, bmp);
                if (gdi_obj_ok(old_bmp)) {
                    paint_scene(mem, &rc);
                    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
                    SelectObject(mem, old_bmp);
                } else {
                    paint_scene(hdc, &rc);
                }
            } else {
                paint_scene(hdc, &rc);
            }
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ACTIVATE:
        if (LOWORD(wParam) != WA_INACTIVE) SetFocus(hwnd);
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_SETFOCUS:
        g.has_focus = 1;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_KILLFOCUS:
        g.has_focus = 0;
        if (!g.key_passed) g.key_down_seen = 0;
        g.click_down_seen = 0;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_KEYDOWN:
        if (g.ready_armed && !g.closing && !g.key_passed &&
            wParam == VK_SPACE && ((lParam & (LPARAM)0x40000000) == 0)) {
            g.key_down_seen = 1;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_KEYUP:
        if (g.ready_armed && !g.closing && !g.key_passed &&
            wParam == VK_SPACE && g.key_down_seen) {
            g.key_passed = 1;
            emit("[G7INPUT] KEY_OK key=SPACE\r\n");
            InvalidateRect(hwnd, NULL, FALSE);
            check_all_passed(hwnd);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_MOUSEMOVE:
        if (g.closing) return 0;
        if (g.click_down_seen) {
            int x = lparam_x(lParam), y = lparam_y(lParam);
            if (!(wParam & MK_LBUTTON)) {
                g.click_down_seen = 0;
                InvalidateRect(hwnd, NULL, FALSE);
            } else if (!g.dragged && (x != g.drag_x || y != g.drag_y)) {
                int dx = x - g.press_x, dy = y - g.press_y;
                g.drag_x = x;
                g.drag_y = y;
                if (++g.drag_steps >= 2 && (dx >= DRAG_PX || dx <= -DRAG_PX ||
                                           dy >= DRAG_PX || dy <= -DRAG_PX)) {
                    g.dragged = 1;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            }
        }
        handle_mouse_move(hwnd, lParam);
        return 0;

    case WM_MOUSELEAVE:
    case WM_CANCELMODE:
        g.click_down_seen = 0;
        InvalidateRect(hwnd, NULL, FALSE);
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_LBUTTONDOWN:
        if (g.ready_armed && g.has_focus && !g.closing && !g.drag_passed) {
            TRACKMOUSEEVENT track = {sizeof(track), TME_LEAVE, hwnd, 0};
            g.click_down_seen = TrackMouseEvent(&track);
            g.drag_steps = g.dragged = 0;
            g.drag_x = g.press_x = lparam_x(lParam);
            g.drag_y = g.press_y = lparam_y(lParam);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_LBUTTONUP:
        if (g.click_down_seen && !g.closing) {
            g.click_down_seen = 0;
            if (!g.click_passed) emit("[G7INPUT] CLICK_OK button=LEFT\r\n");
            g.click_passed = 1;
            if (g.dragged) {
                g.drag_passed = 1;
                emit("[G7INPUT] DRAG_OK button=LEFT\r\n");
            }
            InvalidateRect(hwnd, NULL, FALSE);
            check_all_passed(hwnd);
        }
        return 0;

    case WM_MOUSEWHEEL: {
        int delta = (short)HIWORD(wParam);
        int *total = delta > 0 ? &g.wheel_up : &g.wheel_down;
        if (g.ready_armed && g.has_focus && !g.closing && delta &&
            !(wParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_SHIFT | MK_CONTROL)) &&
            *total < SCROLL_TARGET) {
            *total += delta > 0 ? delta : -delta;
            if (*total >= SCROLL_TARGET) {
                *total = SCROLL_TARGET;
                emit(delta > 0 ? "[G7INPUT] SCROLL_UP_OK\r\n" : "[G7INPUT] SCROLL_DOWN_OK\r\n");
            }
            InvalidateRect(hwnd, NULL, FALSE);
            check_all_passed(hwnd);
        }
        return 0;
    }

    case WM_TIMER:
        if (wParam == TIMER_TICK_ID && !g.closing) {
            ULONGLONG now = GetTickCount64();
            if (g.all_passed) {
                if (now >= g.pass_tick &&
                    (now - g.pass_tick) >= (ULONGLONG)HOLD_MS) {
                    g.closing = 1;
                    KillTimer(hwnd, TIMER_TICK_ID);
                    DestroyWindow(hwnd);
                }
            } else if (now >= g.deadline_tick) {
                g.reason = REASON_TIMEOUT;
                g.end_elapsed_ms = elapsed_u32(g.start_tick, now);
                g.closing = 1;
                KillTimer(hwnd, TIMER_TICK_ID);
                DestroyWindow(hwnd);
            } else {
                DWORD rem_s = (DWORD)((g.deadline_tick - now + 999ULL) / 1000ULL);
                if (rem_s != g.last_shown_sec) {
                    g.last_shown_sec = rem_s;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            }
        }
        return 0;

    case WM_CLOSE:
        if (!g.closing) {
            if (!g.all_passed) {
                g.reason = REASON_CLOSED;
                g.end_elapsed_ms = g.ready_armed
                    ? elapsed_u32(g.start_tick, GetTickCount64()) : 0u;
            }
            g.closing = 1;
            KillTimer(hwnd, TIMER_TICK_ID);
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_TICK_ID);
        PostQuitMessage(g.all_passed ? (int)EXIT_OK
                                     : (g.reason == REASON_TIMEOUT
                                            ? (int)EXIT_TIMEOUT
                                            : (int)EXIT_CLOSED));
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void entry(void) {
    char line[160];
    OSVERSIONINFOW os;
    SYSTEM_INFO sys;
    WNDCLASSEXW wc;
    RECT work;
    HINSTANCE inst;
    HANDLE std_out;
    MSG msg;
    BOOL gm;
    int work_w, work_h, win_w, win_h, win_x, win_y;
    int class_ok = 0;
    int pass = 0;
    const char *result_str = "init_error";
    DWORD elapsed_ms = 0u;
    UINT exit_code = EXIT_INIT_ERROR;

    zero_bytes(&g, sizeof(g));

    zero_bytes(&os, sizeof(os));
    os.dwOSVersionInfoSize = sizeof(os);
    if (RtlGetVersion(&os) != 0 || os.dwMajorVersion != 6 || os.dwMinorVersion > 3)
        ExitProcess(EXIT_UNSUPPORTED);

    GetNativeSystemInfo(&sys);
    if (sys.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64)
        ExitProcess(EXIT_UNSUPPORTED);

    std_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (std_out != NULL && std_out != INVALID_HANDLE_VALUE) {
        DWORD ft = GetFileType(std_out);
        if (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_DISK || ft == FILE_TYPE_PIPE)
            out_handle = std_out;
    }

    {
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

    inst = GetModuleHandleW(NULL);
    init_fonts();

    zero_bytes(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    /* Omit CS_DBLCLKS so rapid clicks always deliver WM_LBUTTONDOWN + WM_LBUTTONUP. */
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); /* IDC_ARROW */
    wc.hbrBackground = NULL;
    wc.lpszClassName = WND_CLASS_NAME;

    if (!RegisterClassExW(&wc)) {
        g.reason = REASON_INIT_ERROR;
        goto done;
    }
    class_ok = 1;

    zero_bytes(&work, sizeof(work));
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0) ||
        work.right <= work.left || work.bottom <= work.top) {
        work.left = 0;
        work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    if (work.right <= work.left) {
        work.left = 0;
        work.right = 800;
    }
    if (work.bottom <= work.top) {
        work.top = 0;
        work.bottom = 600;
    }

    work_w = work.right - work.left;
    work_h = work.bottom - work.top;
    win_w = 780;
    win_h = 560;
    if (win_w > work_w - 24) win_w = work_w - 24;
    if (win_h > work_h - 24) win_h = work_h - 24;
    if (win_w < 320) win_w = work_w;
    if (win_h < 320) win_h = work_h;
    win_x = work.left + (work_w - win_w) / 2;
    win_y = work.top + (work_h - win_h) / 2;

    g.hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_APPWINDOW,
        WND_CLASS_NAME,
        WND_TITLE_TEXT,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        win_x, win_y, win_w, win_h,
        NULL, NULL, inst, NULL);
    if (!g.hwnd) {
        g.reason = REASON_INIT_ERROR;
        goto done;
    }

    ShowWindow(g.hwnd, SW_SHOWNORMAL);
    UpdateWindow(g.hwnd);
    SetWindowPos(g.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(g.hwnd);
    SetForegroundWindow(g.hwnd);
    SetFocus(g.hwnd);
    g.has_focus = (GetFocus() == g.hwnd) ? 1 : 0;

    if (!SetTimer(g.hwnd, TIMER_TICK_ID, TIMER_PERIOD_MS, NULL)) {
        DestroyWindow(g.hwnd);
        g.hwnd = NULL;
        g.reason = REASON_INIT_ERROR;
        goto done;
    }

    g.start_tick = GetTickCount64();
    g.deadline_tick = g.start_tick + (ULONGLONG)TIMEOUT_SEC * 1000ULL;
    g.last_shown_sec = TIMEOUT_SEC;

    wsprintfA(line,
              "[G7INPUT] READY NT=6.%lu build=%lu arch=x64 timeout=%lu move_px=%lu scroll=vertical\r\n",
              os.dwMinorVersion, os.dwBuildNumber,
              TIMEOUT_SEC, MOVE_PX);
    emit(line);
    g.ready_armed = 1;
    InvalidateRect(g.hwnd, NULL, FALSE);

    while ((gm = GetMessageW(&msg, NULL, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (gm < 0 && !g.all_passed && g.reason == REASON_NONE) {
        g.reason = REASON_CLOSED;
        g.end_elapsed_ms = elapsed_u32(g.start_tick, GetTickCount64());
    }

done:
    if (g.all_passed) {
        pass = 1;
        result_str = "ok";
        elapsed_ms = g.pass_elapsed_ms;
        exit_code = EXIT_OK;
    } else if (g.reason == REASON_INIT_ERROR) {
        pass = 0;
        result_str = "init_error";
        elapsed_ms = 0u;
        exit_code = EXIT_INIT_ERROR;
    } else if (g.reason == REASON_TIMEOUT) {
        pass = 0;
        result_str = "timeout";
        elapsed_ms = g.end_elapsed_ms;
        exit_code = EXIT_TIMEOUT;
    } else {
        pass = 0;
        result_str = "closed";
        elapsed_ms = g.ready_armed
            ? (g.end_elapsed_ms ? g.end_elapsed_ms
                                : elapsed_u32(g.start_tick, GetTickCount64()))
            : 0u;
        exit_code = EXIT_CLOSED;
    }

    wsprintfA(line,
              "[G7INPUT] END pass=%d result=%s key=%d move=%d click=%d drag=%d wheel=%d ms=%lu\r\n",
              pass, result_str, g.key_passed, g.move_passed,
              g.click_passed, g.drag_passed, scroll_passed(), elapsed_ms);
    emit(line);

    if (class_ok) UnregisterClassW(WND_CLASS_NAME, inst);
    free_fonts();
    if (com_port != INVALID_HANDLE_VALUE) CloseHandle(com_port);
    ExitProcess(exit_code);
}
