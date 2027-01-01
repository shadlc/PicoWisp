#pragma once

#include <windows.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")

// Shared theme for the PicoWisp window and its WebView2 browser chrome.
namespace pw::theme {

inline COLORREF kPage, kSurface, kBorder, kDivider;
inline COLORREF kLogBackground, kText, kTextSecondary, kTextDisabled;
inline COLORREF kAccent, kAccentHover, kAccentPressed, kAccentDisabled;
inline COLORREF kAccentDisabledText, kSecondaryBorder, kSecondaryHover, kSecondaryPressed;
inline COLORREF kSecondaryDisabled, kInputBorder, kInputDisabled, kSuccess;
inline COLORREF kWarning, kError, kErrorBackground, kSelection;

inline bool dark = false;
inline void apply(int mode) {
    DWORD light = 1, size = sizeof(light);
    if (!mode) RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                             L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    dark = mode == 2 || (!mode && !light);
    kPage = dark ? RGB(21, 26, 33) : RGB(245, 248, 252);
    kSurface = dark ? RGB(29, 34, 42) : RGB(255, 255, 255);
    kBorder = dark ? RGB(55, 66, 80) : RGB(211, 222, 231);
    kDivider = dark ? RGB(55, 66, 80) : RGB(225, 232, 239);
    kLogBackground = dark ? RGB(21, 26, 33) : RGB(245, 248, 252);
    kText = dark ? RGB(232, 239, 248) : RGB(23, 40, 59);
    kTextSecondary = dark ? RGB(177, 192, 211) : RGB(79, 99, 119);
    kTextDisabled = dark ? RGB(137, 153, 172) : RGB(112, 129, 146);
    kAccent = dark ? RGB(108, 171, 255) : RGB(22, 89, 190);
    kAccentHover = dark ? RGB(138, 190, 255) : RGB(16, 72, 165);
    kAccentPressed = dark ? RGB(86, 147, 225) : RGB(15, 57, 131);
    kAccentDisabled = dark ? RGB(38, 46, 56) : RGB(221, 233, 244);
    kAccentDisabledText = dark ? RGB(137, 153, 172) : RGB(85, 110, 134);
    kSecondaryBorder = dark ? RGB(83, 99, 118) : RGB(188, 202, 219);
    kSecondaryHover = dark ? RGB(42, 60, 80) : RGB(232, 243, 253);
    kSecondaryPressed = dark ? RGB(52, 78, 105) : RGB(211, 230, 247);
    kSecondaryDisabled = dark ? RGB(38, 46, 56) : RGB(245, 248, 251);
    kInputBorder = dark ? RGB(83, 99, 118) : RGB(166, 181, 201);
    kInputDisabled = dark ? RGB(38, 46, 56) : RGB(239, 244, 248);
    kSuccess = dark ? RGB(72, 211, 166) : RGB(0, 121, 97);
    kWarning = dark ? RGB(252, 191, 85) : RGB(148, 87, 8);
    kError = dark ? RGB(255, 133, 138) : RGB(181, 49, 48);
    kErrorBackground = dark ? RGB(77, 39, 44) : RGB(253, 231, 233);
    kSelection = dark ? RGB(48, 68, 94) : RGB(214, 228, 248);
}

inline void replaceBrush(HBRUSH& brush, COLORREF color) {
    if (brush) DeleteObject(brush);
    brush = CreateSolidBrush(color);
}

inline void titleBar(HWND hwnd) {
    BOOL enabled = dark;
    DwmSetWindowAttribute(hwnd, 20, &enabled, sizeof(enabled));
}

inline void roundedBox(HDC dc, const RECT& r, int diameter, COLORREF fill, COLORREF edge) {
    int saved = SaveDC(dc);
    SelectObject(dc, GetStockObject(DC_PEN));
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SetDCPenColor(dc, edge);
    SetDCBrushColor(dc, fill);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, diameter, diameter);
    RestoreDC(dc, saved);
}

inline HFONT createFont(UINT dpi, int pointsTenths, int weight, const wchar_t* face = L"Segoe UI") {
    return CreateFontW(-MulDiv(pointsTenths, static_cast<int>(dpi), 720), 0, 0, 0, weight, FALSE,
                       FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

}  // namespace pw::theme
