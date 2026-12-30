/*
 * Glass7 native x64 (NT 6.0-6.3) notification area tray icon and signal bars.
 * Uses NOTIFYICONDATAA_V1_SIZE (104 bytes on x64) for universal Shell32 support
 * across Windows Vista, Windows 7, and Windows 8.1 x64.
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
#include <shellapi.h>
#include "tray.h"

#ifdef _WIN64
typedef char g7_wifi_check_nid_v1[(NOTIFYICONDATAA_V1_SIZE == 104u) ? 1 : -1];
#else
typedef char g7_wifi_check_nid_v1[(NOTIFYICONDATAA_V1_SIZE == 88u) ? 1 : -1];
#endif

static NOTIFYICONDATAA icon;
static HICON shapes[WIFI_UNKNOWN + 1];
static int present;
static int current_level = -1;
static int current_dbm;
static UINT recreated;
static int add_count;
static int modify_count;
static int last_delete_ok;

static void tray_zero(void *ptr, unsigned int len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

int wifi_bars(int dbm) {
    if (dbm < -127 || dbm >= 0) return WIFI_UNKNOWN;
    if (dbm >= -55) return 4;
    if (dbm >= -67) return 3;
    if (dbm >= -75) return 2;
    return 1;
}

void wifi_draw_bars(HDC dc, int left, int bottom, int level, COLORREF color) {
    HBRUSH brush;
    RECT r;
    int i;
    if (level < 1 || level > 4) return;
    brush = CreateSolidBrush(color);
    if (!brush) return;
    for (i = 0; i < 4; ++i) {
        r.left = left + 5 * i;
        r.right = r.left + 4;
        r.bottom = bottom;
        r.top = bottom - 4 - 3 * i;
        if (i < level) FillRect(dc, &r, brush);
        else FrameRect(dc, &r, brush);
    }
    DeleteObject(brush);
}

/* Monochrome 1-bpp fallback icon for minimal/16-color VGA displays. */
static HICON make_mono_icon(int level) {
    BYTE mask[32], pixels[32];
    int x, y;
    for (y = 0; y < 32; ++y) { mask[y] = 255; pixels[y] = 0; }
    for (x = 0; x < 16; ++x) {
        int bar = x / 4;
        int top = 11 - bar * 3;
        for (y = 0; y < 16; ++y) {
            int idx = 2 * y + x / 8;
            BYTE bit = (BYTE)(0x80u >> (x & 7));
            if (level == WIFI_OFF && x < 8 && y < 8 &&
                (x == y || x + y == 7)) {
                mask[idx] &= (BYTE)~bit;
            } else if (y >= top && y <= 14 && x % 4 != 3) {
                mask[idx] &= (BYTE)~bit;
                if ((bar >= level || level == WIFI_UNKNOWN) &&
                    x % 4 == 1 && y > top && y < 14)
                    pixels[idx] |= bit;
            }
        }
    }
    return CreateIcon(GetModuleHandleA(NULL), 16, 16, 1, 1, mask, pixels);
}

/*
 * High-contrast 16x16 32-bpp BGRA signal-bar icon visible on both dark Aero
 * (Vista/7/8.1) and light Classic/VGA taskbars, with automatic 1-bpp fallback.
 */
static HICON make_icon(int level) {
    BITMAPINFO bmi;
    ICONINFO ii;
    void *bits = NULL;
    DWORD *px;
    BYTE mask[32];
    HBITMAP hbm_color;
    HBITMAP hbm_mask;
    HICON hicon;
    int x, y;

    tray_zero(&bmi, (unsigned int)sizeof(bmi));
    bmi.bmiHeader.biSize = (DWORD)sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = 16;
    bmi.bmiHeader.biHeight = -16; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    hbm_color = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, &bits, NULL, 0u);
    if (!hbm_color || !bits) {
        if (hbm_color) DeleteObject(hbm_color);
        return make_mono_icon(level);
    }

    px = (DWORD *)bits;
    for (y = 0; y < 32; ++y) mask[y] = 0xFFu;
    for (y = 0; y < 256; ++y) px[y] = 0x00000000u;

    for (x = 0; x < 16; ++x) {
        int bar = x / 4;
        int dx = x & 3;
        int top = 11 - bar * 3;
        for (y = 0; y < 16; ++y) {
            int idx = 2 * y + (x / 8);
            BYTE bit = (BYTE)(0x80u >> (x & 7));

            if (level == WIFI_OFF && x < 7 && y < 7 &&
                (x == y || x + y == 6)) {
                px[y * 16 + x] = 0xFFE03030u; /* crisp red X */
                mask[idx] &= (BYTE)~bit;
            } else if (dx != 3 && y >= top && y <= 14) {
                int filled = (level >= 1 && level <= 4 && bar < level);
                if (filled) {
                    /* Bright white bar body with dark charcoal right/bottom edge. */
                    px[y * 16 + x] = (dx == 2 || y == 14) ? 0xFF282828u : 0xFFF8F8F8u;
                    mask[idx] &= (BYTE)~bit;
                } else {
                    /* Hollow medium-gray bar outline for unfilled / unknown / off bars. */
                    if (dx == 0 || dx == 2 || y == top || y == 14) {
                        px[y * 16 + x] = 0xFF808080u;
                        mask[idx] &= (BYTE)~bit;
                    }
                }
            }
        }
    }

    hbm_mask = CreateBitmap(16, 16, 1u, 1u, mask);
    if (!hbm_mask) {
        DeleteObject(hbm_color);
        return make_mono_icon(level);
    }

    tray_zero(&ii, (unsigned int)sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmMask = hbm_mask;
    ii.hbmColor = hbm_color;
    hicon = CreateIconIndirect(&ii);

    DeleteObject(hbm_mask);
    DeleteObject(hbm_color);

    if (!hicon) {
        return make_mono_icon(level);
    }
    return hicon;
}

static void publish(void) {
    if (!icon.hIcon) return;
    if (present) {
        if (Shell_NotifyIconA(NIM_MODIFY, &icon)) {
            ++modify_count;
            return;
        }
    }
    if (Shell_NotifyIconA(NIM_ADD, &icon)) {
        present = 1;
        ++add_count;
    } else {
        present = 0;
    }
}

/* Only signal strength and link state go into the tooltip (never SSID). */
void tray_update_state(int level, int dbm, const char *state_tip) {
    char tip[64];
    if (level < 0 || level > WIFI_UNKNOWN) level = WIFI_UNKNOWN;
    if (!shapes[level]) shapes[level] = make_icon(level);
    if (!shapes[level]) {
        current_level = -1;
        current_dbm = 0;
        return;
    }
    if (state_tip && state_tip[0]) {
        lstrcpynA(tip, state_tip, (int)sizeof(tip));
    } else if (level == WIFI_OFF) {
        lstrcpynA(tip, "Wi-Fi - Not connected", (int)sizeof(tip));
    } else if (level == WIFI_UNKNOWN) {
        lstrcpynA(tip, "Wi-Fi - Signal unavailable", (int)sizeof(tip));
    } else {
        wsprintfA(tip, "Wi-Fi - Connected (%d/4 bars, %d dBm)", level, dbm);
    }
    if (present && shapes[level] == icon.hIcon && !lstrcmpA(tip, icon.szTip)) {
        current_level = level;
        current_dbm = dbm;
        return;
    }
    icon.hIcon = shapes[level];
    lstrcpynA(icon.szTip, tip, 64);
    publish();
    if (present) {
        current_level = level;
        current_dbm = dbm;
    } else {
        current_level = -1;
        current_dbm = 0;
    }
}

void tray_update(int level, int dbm) {
    tray_update_state(level, dbm, NULL);
}

void tray_start(HWND window) {
    recreated = RegisterWindowMessageA("TaskbarCreated");
    add_count = 0;
    modify_count = 0;
    last_delete_ok = 0;
    present = 0;
    current_level = -1;
    current_dbm = 0;
    tray_zero(&icon, (unsigned int)sizeof(icon));
    icon.cbSize = NOTIFYICONDATAA_V1_SIZE;
    icon.hWnd = window;
    icon.uID = 1;
    icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    icon.uCallbackMessage = WM_WIFI_ICON;
    icon.hIcon = NULL;
    icon.szTip[0] = '\0';
    tray_update(WIFI_UNKNOWN, 0);
}

int tray_available(void) {
    publish();
    if (!present) {
        current_level = -1;
        current_dbm = 0;
    }
    return present;
}

void tray_stop(void) {
    int i;
    last_delete_ok = 0;
    if (present) {
        last_delete_ok = Shell_NotifyIconA(NIM_DELETE, &icon) ? 1 : 0;
    }
    present = 0;
    current_level = -1;
    current_dbm = 0;
    icon.hIcon = NULL;
    icon.szTip[0] = '\0';
    for (i = 0; i <= WIFI_UNKNOWN; ++i) {
        if (shapes[i]) {
            DestroyIcon(shapes[i]);
            shapes[i] = NULL;
        }
    }
}

int tray_is_present(void) {
    return present;
}

int tray_has_icon(int level) {
    if (level < 0 || level > WIFI_UNKNOWN) return 0;
    return shapes[level] ? 1 : 0;
}

int tray_icon_matches(int level) {
    if (!present || level < 0 || level > WIFI_UNKNOWN) return 0;
    return (shapes[level] && icon.hIcon == shapes[level] &&
            current_level == level)
               ? 1
               : 0;
}

int tray_current_level(void) {
    return present ? current_level : -1;
}

int tray_current_dbm(void) {
    return present ? current_dbm : 0;
}

void tray_current_tip(char *buf, int cap) {
    if (!buf || cap <= 0) return;
    lstrcpynA(buf, present ? icon.szTip : "", cap);
}

int tray_add_count(void) {
    return add_count;
}

int tray_modify_count(void) {
    return modify_count;
}

int tray_last_delete_ok(void) {
    return last_delete_ok;
}

int tray_probe_after_delete(HWND saved_hwnd) {
    NOTIFYICONDATAA probe_nid;
    tray_zero(&probe_nid, (unsigned int)sizeof(probe_nid));
    probe_nid.cbSize = NOTIFYICONDATAA_V1_SIZE;
    probe_nid.hWnd = saved_hwnd;
    probe_nid.uID = 1u;
    probe_nid.uFlags = NIF_TIP;
    if (Shell_NotifyIconA(NIM_MODIFY, &probe_nid)) {
        Shell_NotifyIconA(NIM_DELETE, &probe_nid);
        return 1;
    }
    return 0;
}

int tray_message(HWND window, UINT message, LPARAM event) {
    if (recreated && message == recreated) {
        present = 0;
        publish();
        return 1;
    }
    if (message == WM_WIFI_SHOW ||
        (message == WM_WIFI_ICON &&
         (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK))) {
        ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(window);
        return 1;
    }
    if (message == WM_WIFI_ICON && event == WM_RBUTTONUP) {
        HMENU menu = CreatePopupMenu();
        POINT pt;
        int choice;
        if (!menu) return 1;
        AppendMenuA(menu, MF_STRING, 1, "&Wi-Fi Networks...");
        AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
        AppendMenuA(menu, MF_STRING, 2, "E&xit picker");
        GetCursorPos(&pt);
        SetForegroundWindow(window);
        choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                pt.x, pt.y, 0, window, NULL);
        DestroyMenu(menu);
        PostMessageA(window, WM_NULL, 0, 0);
        if (choice == 1) PostMessageA(window, WM_WIFI_SHOW, 0, 0);
        if (choice == 2) DestroyWindow(window);
        return 1;
    }
    return 0;
}
