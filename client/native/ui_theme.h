#pragma once

#include <windows.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")

// Shared light theme for the PicoWisp window and its WebView2 browser chrome.
namespace pw::theme {

inline COLORREF kPage = RGB(245, 248, 252);
inline COLORREF kSurface = RGB(255, 255, 255);
inline COLORREF kBorder = RGB(211, 222, 231);
inline COLORREF kDivider = RGB(225, 232, 239);
inline COLORREF kLogBackground = RGB(245, 248, 252);
inline COLORREF kText = RGB(23, 40, 59);
inline COLORREF kTextSecondary = RGB(79, 99, 119);
inline COLORREF kTextDisabled = RGB(112, 129, 146);
inline COLORREF kAccent = RGB(22, 89, 190);
inline COLORREF kAccentHover = RGB(16, 72, 165);
inline COLORREF kAccentPressed = RGB(15, 57, 131);
inline COLORREF kAccentDisabled = RGB(221, 233, 244);
inline COLORREF kAccentDisabledText = RGB(85, 110, 134);
inline COLORREF kSecondaryBorder = RGB(188, 202, 219);
inline COLORREF kSecondaryHover = RGB(232, 243, 253);
inline COLORREF kSecondaryPressed = RGB(211, 230, 247);
inline COLORREF kSecondaryDisabled = RGB(245, 248, 251);
inline COLORREF kInputBorder = RGB(166, 181, 201);
inline COLORREF kInputDisabled = RGB(239, 244, 248);
inline COLORREF kSuccess = RGB(0, 121, 97);
inline COLORREF kWarning = RGB(148, 87, 8);
inline COLORREF kError = RGB(181, 49, 48);
inline COLORREF kErrorBackground = RGB(253, 231, 233);
inline COLORREF kSelection = RGB(214, 228, 248);

inline bool dark = false;
inline void apply(int mode) {
    DWORD light = 1, size = sizeof(light);
    if (!mode) RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                             L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    dark = mode == 2 || (!mode && !light);
    if (!dark) return;
    kSurface = RGB(29,34,42); kPage = kLogBackground = RGB(21,26,33);
    kBorder = kDivider = RGB(55,66,80); kText = RGB(232,239,248);
    kTextSecondary = RGB(177,192,211); kTextDisabled = RGB(137,153,172);
    kInputBorder = kSecondaryBorder = RGB(83,99,118);
    kInputDisabled = kSecondaryDisabled = kAccentDisabled = RGB(38,46,56);
    kAccentDisabledText = kTextDisabled; kSecondaryHover = RGB(42,60,80); kSecondaryPressed = RGB(52,78,105);
    kAccent = RGB(108,171,255); kAccentHover = RGB(138,190,255); kAccentPressed = RGB(86,147,225);
    kSuccess = RGB(72,211,166); kWarning = RGB(252,191,85); kError = RGB(255,133,138); kErrorBackground = RGB(77,39,44);
    kSelection = RGB(48, 68, 94);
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
