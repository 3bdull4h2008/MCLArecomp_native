#include "race/race_overlay.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mcla::race::overlay {
namespace {

constexpr wchar_t kWindowClass[] = L"MclaRaceOverlayWindow";
constexpr wchar_t kWindowTitle[] = L"MCLA Time Trial";
constexpr int kPanelWidthDip = 620;
constexpr int kPanelPaddingDip = 18;
constexpr int kTitleHeightDip = 26;
constexpr int kLineHeightDip = 27;
constexpr int kTitleTopDip = 14;
constexpr int kFirstLineTopDip = 52;
constexpr int kBottomPadDip = 18;
constexpr int kHostOffsetXDip = 24;
constexpr int kHostOffsetYDip = 96;
constexpr float kPanelAlpha = 0.66f;
constexpr int kPanelR = 14;
constexpr int kPanelG = 16;
constexpr int kPanelB = 22;
constexpr int kAccentR = 240;
constexpr int kAccentG = 148;
constexpr int kAccentB = 40;

HWND g_window = nullptr;
HFONT g_titleFont = nullptr;
HFONT g_textFont = nullptr;
HBITMAP g_bitmap = nullptr;
HDC g_memoryDc = nullptr;
void* g_pixels = nullptr;
int g_width = 0;
int g_height = 0;
UINT g_dpi = 96;

LRESULT CALLBACK OverlayProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(window, message, wparam, lparam);
}

bool EnsureClass() {
    static bool registered = false;
    if (registered) return true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kWindowClass;
    wc.hCursor = nullptr;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    registered = true;
    return true;
}

bool EnsureWindow(HWND host) {
    if (g_window && IsWindow(g_window)) return true;
    g_window = nullptr;
    if (!EnsureClass()) return false;
    g_window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kWindowClass, kWindowTitle, WS_POPUP, 0, 0, 10, 10, host, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    return g_window != nullptr;
}

void DestroyFonts() {
    if (g_titleFont) {
        DeleteObject(g_titleFont);
        g_titleFont = nullptr;
    }
    if (g_textFont) {
        DeleteObject(g_textFont);
        g_textFont = nullptr;
    }
}

void CreateFonts(UINT dpi, int titlePx, int textPx) {
    DestroyFonts();
    const int titleHeight = -MulDiv(titlePx, static_cast<int>(dpi), 96);
    const int textHeight = -MulDiv(textPx, static_cast<int>(dpi), 96);
    g_titleFont = CreateFontW(titleHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              ANTIALIASED_QUALITY, VARIABLE_PITCH, L"Segoe UI");
    g_textFont = CreateFontW(textHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, VARIABLE_PITCH, L"Segoe UI");
}

void DestroySurface() {
    if (g_memoryDc) {
        DeleteDC(g_memoryDc);
        g_memoryDc = nullptr;
    }
    if (g_bitmap) {
        DeleteObject(g_bitmap);
        g_bitmap = nullptr;
    }
    g_pixels = nullptr;
    g_width = 0;
    g_height = 0;
}

bool EnsureSurface(int width, int height) {
    if (g_memoryDc && g_bitmap && g_width == width && g_height == height) return true;
    DestroySurface();
    g_memoryDc = CreateCompatibleDC(nullptr);
    if (!g_memoryDc) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    g_bitmap = CreateDIBSection(g_memoryDc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!g_bitmap || !pixels) {
        DestroySurface();
        return false;
    }
    if (!SelectObject(g_memoryDc, g_bitmap)) {
        DestroySurface();
        return false;
    }
    g_pixels = pixels;
    g_width = width;
    g_height = height;
    return true;
}

void CompositePanel(uint8_t* pixels, int width, int height) {
    const float panelAlpha = kPanelAlpha;
    for (int i = 0; i < width * height; ++i) {
        uint8_t* p = pixels + static_cast<std::size_t>(i) * 4;
        const int b = p[0];
        const int g = p[1];
        const int r = p[2];
        const float textAlpha = static_cast<float>(std::max({r, g, b})) / 255.0f;
        const float under = panelAlpha * (1.0f - textAlpha);
        const float outAlpha = textAlpha + under;
        const int outB = std::min(255, static_cast<int>(b + kPanelB * under + 0.5f));
        const int outG = std::min(255, static_cast<int>(g + kPanelG * under + 0.5f));
        const int outR = std::min(255, static_cast<int>(r + kPanelR * under + 0.5f));
        p[0] = static_cast<uint8_t>(outB);
        p[1] = static_cast<uint8_t>(outG);
        p[2] = static_cast<uint8_t>(outR);
        p[3] = static_cast<uint8_t>(std::min(255, static_cast<int>(outAlpha * 255.0f + 0.5f)));
    }
}

void FillRectColor(HDC dc, int x, int y, int width, int height, int r, int g, int b) {
    HBRUSH brush = CreateSolidBrush(RGB(r, g, b));
    if (!brush) return;
    RECT rect{x, y, x + width, y + height};
    FillRect(dc, &rect, brush);
    DeleteObject(brush);
}

void DrawTextLine(HDC dc, HFONT font, int x, int y, const wchar_t* text, int length,
                  int r, int g, int b) {
    HFONT previous = static_cast<HFONT>(SelectObject(dc, font));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(r, g, b));
    TextOutW(dc, x, y, text, length);
    SelectObject(dc, previous);
}

void PlaceOverHost(HWND host, int width, int height, int& outX, int& outY) {
    RECT rect{};
    GetWindowRect(host, &rect);
    const int dpiScale = static_cast<int>(g_dpi);
    outX = rect.left + MulDiv(kHostOffsetXDip, dpiScale, 96);
    outY = rect.top + MulDiv(kHostOffsetYDip, dpiScale, 96);
    HMONITOR monitor = MonitorFromWindow(host, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor && GetMonitorInfoW(monitor, &info)) {
        const RECT& work = info.rcWork;
        if (outX + width > work.right) outX = work.right - width;
        if (outY + height > work.bottom) outY = work.bottom - height;
        if (outX < work.left) outX = work.left;
        if (outY < work.top) outY = work.top;
    }
}

}

void Show(void* hostWindow, const std::wstring& title, const std::vector<Line>& lines) {
    HWND host = static_cast<HWND>(hostWindow);
    if (!host || IsIconic(host) || !IsWindowVisible(host) || GetForegroundWindow() != host) {
        Hide();
        return;
    }
    if (!EnsureWindow(host)) return;

    const UINT dpi = GetDpiForWindow(host);
    if (dpi != g_dpi) {
        g_dpi = dpi ? dpi : 96;
        DestroyFonts();
    }
    if (!g_titleFont || !g_textFont)
        CreateFonts(g_dpi, kTitleHeightDip, 19);

    const int pad = MulDiv(kPanelPaddingDip, static_cast<int>(g_dpi), 96);
    const int lineHeight = MulDiv(kLineHeightDip, static_cast<int>(g_dpi), 96);
    const int titleTop = MulDiv(kTitleTopDip, static_cast<int>(g_dpi), 96);
    const int firstLineTop = MulDiv(kFirstLineTopDip, static_cast<int>(g_dpi), 96);
    const int bottomPad = MulDiv(kBottomPadDip, static_cast<int>(g_dpi), 96);
    const int accentWidth = std::max(2, MulDiv(4, static_cast<int>(g_dpi), 96));
    const int width = MulDiv(kPanelWidthDip, static_cast<int>(g_dpi), 96);
    const int height = firstLineTop + static_cast<int>(lines.size()) * lineHeight + bottomPad;
    if (width <= 0 || height <= 0) return;

    if (!EnsureSurface(width, height)) return;

    PatBlt(g_memoryDc, 0, 0, width, height, BLACKNESS);
    FillRectColor(g_memoryDc, 0, 0, accentWidth, height, kAccentR, kAccentG, kAccentB);
    DrawTextLine(g_memoryDc, g_titleFont, pad, titleTop, title.c_str(),
                 static_cast<int>(title.size()), 245, 246, 248);
    int y = firstLineTop;
    for (const Line& line : lines) {
        DrawTextLine(g_memoryDc, g_textFont, pad, y, line.text.c_str(),
                     static_cast<int>(line.text.size()), line.r, line.g, line.b);
        y += lineHeight;
    }

    CompositePanel(static_cast<uint8_t*>(g_pixels), width, height);

    int x = 0, yPos = 0;
    PlaceOverHost(host, width, height, x, yPos);

    SetWindowPos(g_window, HWND_TOPMOST, x, yPos, width, height,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    POINT destination{x, yPos};
    POINT source{0, 0};
    SIZE size{width, height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    HDC screenDc = GetDC(nullptr);
    if (screenDc) {
        UpdateLayeredWindow(g_window, screenDc, &destination, &size, g_memoryDc, &source, 0,
                            &blend, ULW_ALPHA);
        ReleaseDC(nullptr, screenDc);
    }
}

void Hide() {
    if (g_window && IsWindow(g_window)) ShowWindow(g_window, SW_HIDE);
    else g_window = nullptr;
}

void Shutdown() {
    DestroySurface();
    DestroyFonts();
    if (g_window && IsWindow(g_window)) DestroyWindow(g_window);
    g_window = nullptr;
}

}
