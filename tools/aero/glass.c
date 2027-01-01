// SPDX-License-Identifier: MIT
// Verify live glass on the actual desktop. Sample only the center of our
// own two overlapping windows. Never capture or export desktop contents.
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#include <uxtheme.h>

static COLORREF color;
static LRESULT CALLBACK paint(HWND window, UINT msg, WPARAM w, LPARAM l)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(window, &ps);
        HBRUSH brush = CreateSolidBrush(GetWindowLongPtrW(window, GWLP_USERDATA) ? 0 : color);
        FillRect(dc, &ps.rcPaint, brush);
        DeleteObject(brush);
        EndPaint(window, &ps);
        return 0;
    }
    return DefWindowProcW(window, msg, w, l);
}

static void settle(void)
{
    DWORD start = GetTickCount();
    do {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(20);
    } while (GetTickCount() - start < 600);
}

static BOOL sample(HWND back, HWND front, COLORREF value, COLORREF *result)
{
    color = value;
    InvalidateRect(back, NULL, FALSE);
    UpdateWindow(back);
    settle();
    if (FAILED(DwmFlush())) return FALSE;
    RECT r;
    if (!GetClientRect(front, &r)) return FALSE;
    POINT center = {r.right / 2, r.bottom / 2};
    if (!ClientToScreen(front, &center) || WindowFromPoint(center) != front) return FALSE;
    HDC dc = GetDC(NULL);
    if (!dc) return FALSE;
    *result = GetPixel(dc, center.x, center.y);
    ReleaseDC(NULL, dc);
    return *result != CLR_INVALID;
}

void entry(void)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD n, tint = 0;
    BOOL enabled = FALSE, opaque = TRUE;
    BOOL themed = IsThemeActive();
    BOOL glass = SUCCEEDED(DwmIsCompositionEnabled(&enabled)) && enabled &&
                 SUCCEEDED(DwmGetColorizationColor(&tint, &opaque)) && !opaque && themed;
    int red = 0, blue = 0;
    BOOL verified = FALSE;
    if (glass) {
        WNDCLASSW wc = {0};
        wc.lpfnWndProc = paint;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"Glass7CompositionCheck";
        if (!RegisterClassW(&wc)) ExitProcess(2);
        int x = GetSystemMetrics(SM_CXSCREEN)/2, y = GetSystemMetrics(SM_CYSCREEN)/2;
        HWND back = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP,
            x-210,y-140,420,280,NULL,NULL,wc.hInstance,NULL);
        HWND front = CreateWindowExW(0, wc.lpszClassName, L"Glass7 Aero",
            WS_CAPTION | WS_POPUP, x-160,y-92,320,184,back,NULL,wc.hInstance,NULL);
        if (!back || !front) ExitProcess(3);
        SetWindowLongPtrW(front, GWLP_USERDATA, 1);
        MARGINS margins = {-1,-1,-1,-1};
        BOOL extended = SUCCEEDED(DwmExtendFrameIntoClientArea(front, &margins));
        ShowWindow(back, SW_SHOWNOACTIVATE);
        ShowWindow(front, SW_SHOW);
        settle();
        COLORREF first, second, third;
        if (extended && sample(back, front, RGB(255,0,0), &first) &&
            sample(back, front, RGB(0,0,255), &second) &&
            sample(back, front, RGB(255,0,0), &third)) {
            red = GetRValue(first) - GetRValue(second);
            blue = GetBValue(second) - GetBValue(first);
            verified = red > 8 && blue > 8 &&
                GetRValue(third) - GetRValue(second) > 8 && GetBValue(second) - GetBValue(third) > 8;
        }
        DestroyWindow(front);
        DestroyWindow(back);
    }
    char line[192];
    int size = wsprintfA(line, "G7GLASS composition=%u themed=%u opaque=%u red_delta=%d blue_delta=%d verified=%u\r\n",
                        !!enabled, !!themed, !!opaque, red, blue, !!verified);
    if (!WriteFile(out, line, size, &n, NULL) || n != (DWORD)size) ExitProcess(4);
    ExitProcess(verified ? 0 : 1);
}
