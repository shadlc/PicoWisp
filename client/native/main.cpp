#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dbt.h>
#include <objbase.h>
#include <uxtheme.h>

#include "browser.h"
#include "proxy.h"
#include "resource.h"
#include "session.h"
#include "ui_theme.h"
#include "preferences.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <ctime>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace pw;
namespace p = prefs;
using prefs::tr;

constexpr wchar_t kWindowClass[] = L"PicoWispNativeWindow";
constexpr wchar_t kProjectURL[] = L"https://github.com/shadlc/PicoWisp";
constexpr int kNetworkRowHeight = 25;
constexpr int kMinClientHeight = 460;
constexpr wchar_t kAppVersion[] = PW_VERSION_TEXT;
constexpr wchar_t kDefaultProxyAddress[] = L"127.0.0.1";
constexpr uint16_t kDefaultProxyPort = 7890;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"PicoWisp";
constexpr UINT kTrayIconId = 1;
constexpr UINT kTrayCallbackMessage = WM_APP + 5;
constexpr UINT_PTR kStatsTimerId = 1;
constexpr UINT_PTR kReconnectTimerId = 2;
constexpr UINT_PTR kTrayCheckTimerId = 3;

enum TrayCommand : UINT {
    IDM_TRAY_TOGGLE = 40001,
    IDM_TRAY_BROWSER = 40002,
    IDM_TRAY_PROXY = 40003,
    IDM_TRAY_ABOUT = 40004,
    IDM_TRAY_EXIT = 40005,
    IDM_TRAY_BOOTSEL = 40006,
    IDM_RECORD, IDM_REPORTS, IDM_MINI, IDM_DETAILS, IDM_CONNECTIONS,
};

enum ControlId : int {
    IDC_TAB_HOME = 101,
    IDC_TAB_SETTINGS,
    IDC_MENU,
    IDC_PORT_COMBO,
    IDC_REFRESH,
    IDC_CONNECT,
    IDC_CONNECTION_STATUS,
    IDC_WIFI_HEADING,
    IDC_WIFI_STATUS,
    IDC_SCAN,
    IDC_WIFI_DISCONNECT,
    IDC_NETWORKS,

    IDC_LISTEN_LABEL,
    IDC_PORT_LABEL,
    IDC_PROXY_ADDRESS,
    IDC_PROXY_PORT,
    IDC_PROXY_STATUS,
    IDC_PROXY,
    IDC_BROWSER,
    IDC_AUTOSTART,
    IDC_PROXY_STATS,

    IDC_PICO_SAVE,
    IDC_PICO_MESSAGE,
    IDC_LOG,
    IDC_SERIAL_LABEL,
    IDC_TRAFFIC_STATS,
    IDC_PICO_LABEL = 130,
    IDC_PICO_FIELD = 150,
    IDC_BACKUP = 290, IDC_RESTORE,
    IDC_GROUP = 300, IDC_ACTION, IDC_RESET, IDC_CLEAR_HISTORY, IDC_CLEAR_CACHE, IDC_PREF = 310,

    IDC_WIFI_DLG_SSID_LABEL = 201,
    IDC_WIFI_DLG_SSID,
    IDC_WIFI_DLG_PASSWORD_LABEL,
    IDC_WIFI_DLG_PASSWORD,
    IDC_WIFI_DLG_SHOW,
    IDC_WIFI_DLG_STATUS,
    IDC_WIFI_DLG_CONNECT,
    IDC_WIFI_DLG_CANCEL,
    IDC_WIFI_DLG_SLOT,
    IDC_WIFI_DLG_SLOT_LABEL,
};

enum : UINT {
    WM_APP_WORK = WM_APP + 1,
    WM_APP_STATUS = WM_APP + 2,
    WM_APP_LOG = WM_APP + 3,
    WM_APP_LOST = WM_APP + 4,
    WM_APP_MENU = WM_APP + 6,
    WM_APP_DROPDOWN = WM_APP + 7,
};

enum class WorkKind { SerialOpen, WifiConnect, WifiDisconnect, Scan, PicoSettings };
enum class Page { Home, Settings };

enum SettingField {
    UsbVid, UsbPid, Manufacturer,
    Tunnels, Power, Led, Region, JoinTime, RetryTime, TcpTime, SignalTime,
    Address, Mask, Gateway, Dns, AutoJoin, Reconnect, Profile, Forget, FieldCount
};

bool settingEdit(int i) {
    return i == UsbVid || i == UsbPid || i == Manufacturer || i == Tunnels || (i >= JoinTime && i <= TcpTime) ||
           (i >= Address && i <= Dns);
}

bool settingCheckbox(int i) {
    return i == AutoJoin || i == Reconnect || i == Forget;
}

struct WorkResult {
    WorkKind kind = WorkKind::SerialOpen;
    bool ok = false;
    std::wstring error;
    int maxConnections = 0;
    std::vector<WifiNetwork> networks;
    uint64_t generation = 0;
    bool fromWifiDialog = false;
    bool reboot = false;
    bool reconnectSerial = false;
    bool forgot = false;
};

struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
};

struct LostEvent {
    uint64_t generation = 0;
    std::wstring message;
};

bool isTabButton(int id) {
    return id == IDC_TAB_HOME || id == IDC_TAB_SETTINGS;
}

bool isInputControl(int id) {
    return id == IDC_PREF + static_cast<int>(p::Preferred) || id == IDC_PREF + static_cast<int>(p::HomeUrl) || id == IDC_PROXY_ADDRESS || id == IDC_PROXY_PORT || settingEdit(id - IDC_PICO_FIELD) ||
           id == IDC_WIFI_DLG_SSID || id == IDC_WIFI_DLG_PASSWORD;
}

const wchar_t* networkSecurity(const WifiNetwork& network) {
    if (network.saved) return tr(L"Saved", L"已保存");
    return network.authMode ? tr(L"Secured", L"加密") : tr(L"Open", L"开放");
}

std::wstring displaySsid(const std::string& raw) {
    std::wstring text = utf8ToWide(raw);
    for (wchar_t& c : text) {
        if (std::iswcntrl(c)) c = L' ';
    }
    return text.empty() ? L"(hidden network)" : text;
}

std::wstring trimText(const std::wstring& text) {
    size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

bool isIPv4Address(const std::wstring& text) {
    in_addr address{};
    return InetPtonW(AF_INET, text.c_str(), &address) == 1;
}

bool parsePortText(const std::wstring& text, uint16_t& port) {
    if (text.empty() || text.size() > 5) return false;
    uint32_t value = 0;
    for (wchar_t c : text) {
        if (c < L'0' || c > L'9') return false;
        value = value * 10 + static_cast<uint32_t>(c - L'0');
    }
    if (value == 0 || value > 65535) return false;
    port = static_cast<uint16_t>(value);
    return true;
}

void loadProxySettings(std::wstring& address, uint16_t& port) {
    auto saved = p::read(L"Address", L"", L"Proxy");
    address = isIPv4Address(saved) ? saved : kDefaultProxyAddress;
    port = static_cast<uint16_t>(p::number(L"Port", kDefaultProxyPort, 1, 65535, L"Proxy"));
}

LSTATUS saveProxySettings(const std::wstring& address, uint16_t port) {
    return p::write(L"Address", address, L"Proxy") && p::write(L"Port", std::to_wstring(port), L"Proxy")
        ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}

bool isAutoStartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    DWORD type = 0;
    DWORD bytes = 0;
    bool enabled = RegQueryValueExW(key, kRunValue, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
                   type == REG_SZ && bytes > sizeof(wchar_t);
    RegCloseKey(key);
    return enabled;
}

LSTATUS setAutoStart(bool enable) {
    HKEY key = nullptr;
    LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr,
                                     &key, nullptr);
    if (status != ERROR_SUCCESS) return status;
    if (enable) {
        wchar_t path[MAX_PATH]{};
        DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (length == 0 || length >= std::size(path) - 1) {
            status = ERROR_INSUFFICIENT_BUFFER;
        } else {
            std::wstring command = L"\"" + std::wstring(path, length) + L"\"";
            status = RegSetValueExW(key, kRunValue, 0, REG_SZ,
                                    reinterpret_cast<const BYTE*>(command.c_str()),
                                    static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        status = RegDeleteValueW(key, kRunValue);
        if (status == ERROR_FILE_NOT_FOUND) status = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return status;
}

std::wstring formatBytes(uint64_t bytes) {
    wchar_t buffer[48]{};
    if (bytes < 1024) {
        swprintf_s(buffer, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ull * 1024ull) {
        swprintf_s(buffer, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1024ull * 1024ull * 1024ull) {
        swprintf_s(buffer, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes < 1024ull * 1024ull * 1024ull * 1024ull) {
        swprintf_s(buffer, L"%.1f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else {
        swprintf_s(buffer, L"%.1f TB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0 * 1024.0));
    }
    return buffer;
}

// Win10 can paint black checkbox captions despite DarkMode_Explorer. Keep native input and accessibility.
LRESULT CALLBACK checkProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg != WM_PAINT && msg != WM_PRINTCLIENT) return DefSubclassProc(hwnd, msg, wp, lp);
    PAINTSTRUCT ps{};
    HDC dc = msg == WM_PAINT ? BeginPaint(hwnd, &ps) : reinterpret_cast<HDC>(wp);
    int saved = SaveDC(dc);
    RECT r{};
    GetClientRect(hwnd, &r);
    SetDCBrushColor(dc, theme::kSurface);
    FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    int dpi = GetDpiForWindow(hwnd);
    int size = MulDiv(14, dpi, 96), top = (r.bottom - size) / 2;
    RECT box{0, top, size, top + size};
    bool enabled = IsWindowEnabled(hwnd) != FALSE;
    bool checked = SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
    auto state = SendMessageW(hwnd, BM_GETSTATE, 0, 0);
    COLORREF edge = !enabled ? theme::kTextDisabled : (state & BST_PUSHED) ? theme::kAccentPressed :
                    (state & BST_HOT) ? theme::kAccentHover : checked ? theme::kAccent : theme::kTextSecondary;
    theme::roundedBox(dc, box, MulDiv(4, dpi, 96), checked ? edge : theme::kSurface, edge);
    if (checked) {
        HPEN pen = CreatePen(PS_SOLID, MulDiv(2, dpi, 96), theme::kSurface);
        auto old = SelectObject(dc, pen);
        MoveToEx(dc, size / 4, top + size / 2, nullptr);
        LineTo(dc, size * 3 / 7, top + size * 5 / 7);
        LineTo(dc, size * 3 / 4, top + size / 3);
        SelectObject(dc, old);
        DeleteObject(pen);
    }
    wchar_t text[256]{};
    GetWindowTextW(hwnd, text, ARRAYSIZE(text));
    SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, enabled ? theme::kText : theme::kTextDisabled);
    r.left = size + MulDiv(6, dpi, 96);
    auto ui = SendMessageW(hwnd, WM_QUERYUISTATE, 0, 0);
    DrawTextW(dc, text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | ((ui & UISF_HIDEACCEL) ? DT_HIDEPREFIX : 0));
    if (GetFocus() == hwnd && !(ui & UISF_HIDEFOCUS)) DrawFocusRect(dc, &r);
    RestoreDC(dc, saved);
    if (msg == WM_PAINT) EndPaint(hwnd, &ps);
    return 0;
}

std::wstring controlText(HWND control) {
    int length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    int copied = GetWindowTextW(control, text.data(), length + 1);
    text.resize(static_cast<size_t>(copied));
    return text;
}

// Keep combo selection and type-ahead, but use the same popup as the tray menu.
LRESULT CALLBACK comboProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK ||
        (msg == WM_KEYDOWN && (wp == VK_F4 || wp == VK_SPACE || wp == VK_RETURN)) ||
        (msg == WM_SYSKEYDOWN && wp == VK_DOWN) || (msg == CB_SHOWDROPDOWN && wp)) {
        if (IsWindowEnabled(hwnd)) {
            SetFocus(hwnd);
            SendMessageW(GetParent(hwnd), WM_APP_DROPDOWN, reinterpret_cast<WPARAM>(hwnd), 0);
        }
        return TRUE;
    }
    if (msg != WM_PAINT && msg != WM_PRINTCLIENT) {
        auto result = DefSubclassProc(hwnd, msg, wp, lp);
        if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_ENABLE || msg == CB_SETCURSEL ||
            msg == WM_KEYDOWN || msg == WM_LBUTTONUP || msg == WM_MOUSEWHEEL) InvalidateRect(hwnd, nullptr, FALSE);
        return result;
    }
    PAINTSTRUCT ps{};
    HDC dc = msg == WM_PAINT ? BeginPaint(hwnd, &ps) : reinterpret_cast<HDC>(wp);
    int saved = SaveDC(dc);
    auto S = [hwnd](int n) { return MulDiv(n, GetDpiForWindow(hwnd), 96); };
    RECT r{};
    GetClientRect(hwnd, &r);
    bool enabled = IsWindowEnabled(hwnd) != FALSE;
    SetDCBrushColor(dc, theme::kSurface);
    FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    theme::roundedBox(dc, r, S(7), enabled ? theme::kSurface : theme::kInputDisabled,
                      GetFocus() == hwnd ? theme::kAccent : theme::kInputBorder);
    int x = r.right - S(13), y = r.bottom / 2;
    POINT arrow[] = {{x-S(4), y-S(2)}, {x, y+S(2)}, {x+S(4), y-S(2)}};
    HPEN pen = CreatePen(PS_SOLID, S(1), enabled ? theme::kTextSecondary : theme::kTextDisabled);
    SelectObject(dc, pen);
    Polyline(dc, arrow, 3);
    r.left += S(7); r.right -= S(25);
    SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, enabled ? theme::kText : theme::kTextDisabled);
    auto text = controlText(hwnd);
    DrawTextW(dc, text.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    RestoreDC(dc, saved);
    DeleteObject(pen);
    if (msg == WM_PAINT) EndPaint(hwnd, &ps);
    return 0;
}

// Keep edit selection and clipboard support; paint only the scroll track ourselves.
SCROLLINFO logScroll(HWND edit) {
    RECT area{};
    SendMessageW(edit, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&area));
    HDC dc = GetDC(edit);
    auto old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(edit, WM_GETFONT, 0, 0)));
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(edit, dc);
    SCROLLINFO info{sizeof(info)};
    info.nPage = std::max<LONG>(1, (area.bottom - area.top) / std::max<LONG>(1, tm.tmHeight));
    info.nMax = static_cast<int>(SendMessageW(edit, EM_GETLINECOUNT, 0, 0)) - 1;
    info.nPos = static_cast<int>(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0));
    return info;
}

LRESULT CALLBACK scrollBarProc(HWND bar, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    HWND edit = reinterpret_cast<HWND>(data);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEWHEEL) return SendMessageW(edit, msg, wp, lp);
    if (msg == WM_LBUTTONUP && GetCapture() == bar) { ReleaseCapture(); return 0; }
    if (msg == WM_CAPTURECHANGED) InvalidateRect(bar, nullptr, FALSE);
    if (msg != WM_PAINT && msg != WM_LBUTTONDOWN && !(msg == WM_MOUSEMOVE && GetCapture() == bar))
        return DefSubclassProc(bar, msg, wp, lp);
    bool list = id == IDC_NETWORKS;
    SCROLLINFO info{sizeof(info)};
    if (list) {
        info.nMax = ListView_GetItemCount(edit) - 1;
        info.nPage = std::max(1, ListView_GetCountPerPage(edit));
        info.nPos = ListView_GetTopIndex(edit);
    } else info = logScroll(edit);
    RECT r{};
    GetClientRect(bar, &r);
    int height = r.bottom, lines = info.nMax + 1, page = static_cast<int>(info.nPage);
    int range = std::max(0, lines - page);
    int thumb = std::min(height, std::max(MulDiv(18, GetDpiForWindow(bar), 96), MulDiv(height, page, std::max(1, lines))));
    int travel = height - thumb;
    int top = range ? MulDiv(std::min(info.nPos, range), travel, range) : 0;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(bar, &ps);
        SetDCBrushColor(dc, list ? theme::kSurface : theme::kLogBackground);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (range && travel) {
            int inset = std::max<int>(1, r.right / 4);
            RECT grip{inset, top, r.right - inset, top + thumb};
            auto color = GetCapture() == bar ? theme::kAccent : theme::kInputBorder;
            theme::roundedBox(dc, grip, r.right, color, color);
        }
        EndPaint(bar, &ps);
    } else if (range && travel) {
        int y = static_cast<short>(HIWORD(lp));
        if (msg == WM_LBUTTONDOWN) {
            SetWindowLongPtrW(bar, GWLP_USERDATA, y >= top && y < top + thumb ? y - top : thumb / 2);
            SetCapture(bar);
        }
        int offset = static_cast<int>(GetWindowLongPtrW(bar, GWLP_USERDATA));
        int pos = MulDiv(std::clamp(y - offset, 0, travel), range, travel);
        if (list) {
            RECT row{};
            if (ListView_GetItemRect(edit, info.nPos, &row, LVIR_BOUNDS))
                ListView_Scroll(edit, 0, (pos - info.nPos) * (row.bottom - row.top));
        } else SendMessageW(edit, EM_LINESCROLL, 0, pos - info.nPos);
        InvalidateRect(bar, nullptr, FALSE);
    }
    return 0;
}

LRESULT CALLBACK networkListProc(HWND list, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto result = DefSubclassProc(list, msg, wp, lp);
    if (msg == WM_PAINT || msg == WM_MOUSEWHEEL || msg == WM_VSCROLL || msg == WM_KEYDOWN)
        InvalidateRect(reinterpret_cast<HWND>(data), nullptr, FALSE);
    return result;
}

LRESULT CALLBACK logEditProc(HWND edit, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    if (msg == WM_MOUSEWHEEL) {
        int delta = GET_WHEEL_DELTA_WPARAM(wp) + static_cast<int>(GetWindowLongPtrW(edit, GWLP_USERDATA));
        SetWindowLongPtrW(edit, GWLP_USERDATA, delta % WHEEL_DELTA);
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        if (lines == WHEEL_PAGESCROLL) lines = logScroll(edit).nPage;
        SendMessageW(edit, EM_LINESCROLL, 0, -(delta / WHEEL_DELTA) * static_cast<int>(lines));
        return 0;
    }
    auto result = DefSubclassProc(edit, msg, wp, lp);
    if (msg == WM_PAINT || msg == WM_VSCROLL || msg == EM_LINESCROLL || msg == WM_SETTEXT)
        InvalidateRect(reinterpret_cast<HWND>(data), nullptr, FALSE);
    return result;
}

void applyControlTheme(HWND control, const wchar_t* className, DWORD style) {
    if (!control) return;
    if (theme::dark) SetWindowTheme(control, L"DarkMode_Explorer", nullptr);
    if (wcscmp(className, L"COMBOBOX") == 0) SetWindowSubclass(control, comboProc, 1, 0);
    if (wcscmp(className, L"BUTTON") == 0 && (style & BS_TYPEMASK) == BS_AUTOCHECKBOX)
        SetWindowSubclass(control, checkProc, 1, 0);
}

// Shared caption for small owned windows. Keep keyboard and screen-reader button semantics.
constexpr int kDismiss = 390;
LRESULT CALLBACK dismissProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE && !GetPropW(hwnd, L"Hover")) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&track);
        SetPropW(hwnd, L"Hover", reinterpret_cast<HANDLE>(1));
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE || msg == WM_NCDESTROY) {
        RemovePropW(hwnd, L"Hover");
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, dismissProc, id);
        else InvalidateRect(hwnd, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void addDismiss(HWND hwnd, HINSTANCE instance, int dpi) {
    RECT r{};
    GetClientRect(hwnd, &r);
    int size = MulDiv(26, dpi, 96), inset = MulDiv(6, dpi, 96);
    HWND button = CreateWindowExW(0, L"BUTTON", tr(L"Close", L"关闭"), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                  r.right - size - inset, inset, size, size, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kDismiss)), instance, nullptr);
    SetWindowSubclass(button, dismissProc, 1, 0);
    int corner = 2;
    DwmSetWindowAttribute(hwnd, 33, &corner, sizeof(corner));
}

void drawDismiss(const DRAWITEMSTRUCT& item, int dpi) {
    HDC dc = item.hDC;
    int saved = SaveDC(dc);
    SetDCBrushColor(dc, theme::kSurface);
    FillRect(dc, &item.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    bool hot = GetPropW(item.hwndItem, L"Hover") || (item.itemState & ODS_SELECTED) || (item.itemState & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS;
    if (hot) theme::roundedBox(dc, item.rcItem, MulDiv(10,dpi,96), theme::kSecondaryHover, theme::kSecondaryHover);
    int c = item.rcItem.right / 2, d = MulDiv(4,dpi,96);
    HPEN pen = CreatePen(PS_SOLID, MulDiv(1,dpi,96), hot ? theme::kText : theme::kTextSecondary);
    SelectObject(dc, pen);
    MoveToEx(dc,c-d,c-d,nullptr); LineTo(dc,c+d+1,c+d+1);
    MoveToEx(dc,c-d,c+d,nullptr); LineTo(dc,c+d+1,c-d-1);
    RestoreDC(dc, saved);
    DeleteObject(pen);
}

void drawCaption(HWND hwnd, HDC dc, HFONT font, int dpi) {
    RECT r{}; GetClientRect(hwnd, &r);
    r.left = MulDiv(16,dpi,96); r.right -= MulDiv(38,dpi,96); r.bottom = MulDiv(38,dpi,96);
    wchar_t title[128]{}; GetWindowTextW(hwnd, title, 128);
    int saved = SaveDC(dc);
    SelectObject(dc, font); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, theme::kText);
    DrawTextW(dc, title, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    RestoreDC(dc,saved);
}

POINT popupPosition(HWND owner, int width, int height) {
    RECT r{};
    bool anchored = owner && IsWindowVisible(owner) && !IsIconic(owner) && GetWindowRect(owner, &r);
    MONITORINFO monitor{sizeof(monitor)};
    HMONITOR display = anchored ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                                : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (GetMonitorInfoW(display, &monitor)) {
        auto work = monitor.rcWork;
        POINT pos = anchored
            ? POINT{r.left + (r.right - r.left - width) / 2, r.top + (r.bottom - r.top - height) / 2}
            : POINT{work.left + (work.right - work.left - width) / 2, work.top + (work.bottom - work.top - height) / 2};
        return POINT{std::clamp(pos.x, work.left, std::max(work.left, work.right - width)),
                     std::clamp(pos.y, work.top, std::max(work.top, work.bottom - height))};
    }
    return POINT{0, 0};
}

class App;

struct PaintBuffer {
    PaintBuffer() = default;
    PaintBuffer(const PaintBuffer&) = delete;
    PaintBuffer& operator=(const PaintBuffer&) = delete;
    ~PaintBuffer() { release(); }

    void release() {
        if (!dc) return;
        if (bitmap) {
            SelectObject(dc, previous);
            DeleteObject(bitmap);
        }
        DeleteDC(dc);
        dc = nullptr;
        bitmap = nullptr;
        previous = nullptr;
        width = height = 0;
    }

    bool ensure(HDC reference, int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (dc && bitmap && w == width && h == height) return true;
        release();
        dc = CreateCompatibleDC(reference);
        if (!dc) return false;
        bitmap = CreateCompatibleBitmap(reference, w, h);
        if (!bitmap) {
            DeleteDC(dc);
            dc = nullptr;
            return false;
        }
        previous = SelectObject(dc, bitmap);
        width = w;
        height = h;
        return true;
    }

    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previous = nullptr;
    int width = 0;
    int height = 0;
};

class InfoWindow {
    friend int runWindowChecks(App&);

public:
    enum : int { kReportLink = 501, kGitHubLink = 502, kNoticesLink = 503 };

    explicit InfoWindow(HINSTANCE instance, bool network = false) : instance_(instance), network_(network) {
        refreshTheme();
    }

    void scale(int dpi) {
        if (dpi == dpi_ && fontBody_) return;
        dpi_ = dpi;
        auto oldBody = fontBody_;
        if (fontTitle_) DeleteObject(fontTitle_);
        if (fontSmall_) DeleteObject(fontSmall_);
        if (icon_) DestroyIcon(icon_);
        fontTitle_ = theme::createFont(dpi_, 150, FW_SEMIBOLD);
        fontBody_ = theme::createFont(dpi_, 93, FW_NORMAL);
        fontSmall_ = theme::createFont(dpi_, 85, FW_NORMAL);
        icon_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                              S(46), S(46), LR_DEFAULTCOLOR));
        if (link_) SendMessageW(link_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
        if (notices_) SendMessageW(notices_, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
        if (oldBody) DeleteObject(oldBody);
    }

    ~InfoWindow() {
        if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
        for (HFONT font : {fontTitle_, fontBody_, fontSmall_}) {
            if (font) DeleteObject(font);
        }
        if (white_) DeleteObject(white_);
        if (divider_) DeleteObject(divider_);
        if (icon_) DestroyIcon(icon_);
    }

    bool translate(MSG& message) const {
        return hwnd_ && IsWindowVisible(hwnd_) && IsDialogMessageW(hwnd_, &message);
    }

    bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

    HWND window() const { return hwnd_; }

    void refreshLanguage() {
        if (!hwnd_) return;
        SetWindowTextW(hwnd_, network_ ? tr(L"Network details", L"网络详情") : tr(L"About", L"关于"));
        if (link_ && network_)
            SetWindowTextW(link_, tr(L"<a>Copy performance report</a>", L"<a>复制性能报告</a>"));
        if (notices_) {
            SetWindowTextW(notices_, tr(L"<a>Licenses &amp; notices</a>", L"<a>许可与声明</a>"));
            layoutAboutLinks();
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void refreshTheme() {
        theme::replaceBrush(white_, theme::kSurface);
        theme::replaceBrush(divider_, theme::kDivider);
        if (!hwnd_) return;
        SetWindowTheme(hwnd_, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        theme::titleBar(hwnd_);
        for (HWND control : {link_, notices_}) {
            if (!control) continue;
            SetWindowTheme(control, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
            styleLink(control);
        }
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    void update(const std::shared_ptr<PicoSession>& session, std::wstring endpoint, bool running, bool browsing,
                const ProxyServer::Stats& stats, uint64_t downTotal, uint64_t upTotal) {
        decltype(rows_) next;
        source = session;
        auto status = session ? session->status() : std::nullopt;
        auto info = session ? session->deviceInfo() : DeviceInfo{};
        bool online = status && status->isConnected();
        next[0] = online ? displaySsid(status->ssid) : tr(L"Not connected", L"未连接");
        next[1] = online && !status->ip.empty() ? utf8ToWide(status->ip) : L"—";
        next[2] = online && status->rssi ? std::to_wstring(status->rssi) + L" dBm" : L"—";
        next[3] = running ? tr(L"Running", L"运行中") : tr(L"Stopped", L"已停止");
        next[4] = std::move(endpoint);
        next[5] = browsing ? tr(L"Via Pico", L"通过 Pico") : tr(L"Closed", L"未打开");
        next[6] = std::to_wstring(stats.activeClients);
        next[7] = L"↓ " + formatBytes(stats.bytesDown) + L"    ↑ " + formatBytes(stats.bytesUp);
        next[8] = L"↓ " + formatBytes(downTotal) + L"    ↑ " + formatBytes(upTotal);
        next[9] = info.version.empty() ? L"—" : utf8ToWide(info.version);
        wchar_t elapsed[32]{};
        swprintf_s(elapsed, L"%u:%02u:%02u", info.uptime / 3600, info.uptime / 60 % 60, info.uptime % 60);
        next[10] = info.version.empty() ? L"—" : elapsed;
        next[11] = info.ringBytes ? formatBytes(info.ringBytes) : L"—";
        next[12] = info.peaks.sampled && info.ringCount && info.peaks.rings <= info.ringCount
            ? std::to_wstring(info.peaks.rings) + L" / " + std::to_wstring(info.ringCount) : L"—";
        next[13] = info.peaks.sampled ? formatBytes(info.peaks.queueBytes) : L"—";
        const auto& h = info.health;
        next[14] = h.capacity ? formatBytes(h.capacity - h.used) + L" / " + formatBytes(h.capacity) : L"—";
        next[15] = h.capacity ? formatBytes(h.capacity - h.peak) : L"—";
        next[16] = h.capacity ? std::to_wstring(h.failures) : L"—";
        next[17] = !h.capacity ? L"—" : h.watchdog ? tr(L"Yes", L"是") : tr(L"No", L"否");
        if (next == rows_) return;
        rows_ = std::move(next);
        if (visible()) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    std::weak_ptr<PicoSession> source;
    std::function<void()> openGitHub;
    std::function<void()> openNotices;

    void copyReport(HWND hwnd) {
        auto session = source.lock();
        auto text = session ? session->performanceReport() : std::wstring{};
        bool copied = false;
        if (!text.empty()) {
            size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (data) {
                if (void* dest = GlobalLock(data)) {
                    memcpy(dest, text.c_str(), bytes);
                    GlobalUnlock(data);
                    if (OpenClipboard(hwnd)) {
                        copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
                        CloseClipboard();
                    }
                }
                if (!copied) GlobalFree(data);
            }
        }
        SetWindowTextW(link_, text.empty() ? tr(L"<a>No samples · retry</a>", L"<a>暂无样本 · 重试</a>") :
            copied ? tr(L"<a>Copied · copy again</a>", L"<a>已复制 · 再次复制</a>") : tr(L"<a>Copy failed · retry</a>", L"<a>复制失败 · 重试</a>"));
        styleLink(link_);
    }

    void show(HWND owner) {
        if (!hwnd_) { scale(GetDpiForWindow(owner)); create(owner); }
        if (!hwnd_) return;
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        theme::titleBar(hwnd_);
        SetForegroundWindow(hwnd_);
        SetFocus(link_);
    }

    void close() {
        if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    }

private:
    int S(int value) const { return static_cast<int>(value * dpi_ / 96.0 + 0.5); }

    static void styleLink(HWND link) {
        LITEM item{};
        item.mask = LIF_ITEMINDEX | LIF_STATE;
        item.state = item.stateMask = LIS_DEFAULTCOLORS;
        SendMessageW(link, LM_SETITEM, 0, reinterpret_cast<LPARAM>(&item));
    }

    void layoutAboutLinks() {
        const wchar_t* github = L"GitHub";
        const wchar_t* notices = tr(L"Licenses & notices", L"许可与声明");
        HDC dc = GetDC(hwnd_);
        HGDIOBJ previous = SelectObject(dc, fontSmall_);
        SIZE first{}, second{};
        GetTextExtentPoint32W(dc, github, static_cast<int>(wcslen(github)), &first);
        GetTextExtentPoint32W(dc, notices, static_cast<int>(wcslen(notices)), &second);
        SelectObject(dc, previous);
        ReleaseDC(hwnd_, dc);
        int x = S(74);
        MoveWindow(link_, x, S(82), first.cx + S(4), S(22), TRUE);
        MoveWindow(notices_, x + first.cx + S(16), S(82), second.cx + S(4), S(22), TRUE);
    }

    void create(HWND owner) {
        static bool registered = false;
        if (!registered) {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &InfoWindow::windowProc;
            wc.hInstance = instance_;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = nullptr;
            wc.hIcon = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                                    GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
            wc.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                                      GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
            wc.lpszClassName = L"PicoWispInfoWindow";
            if (!RegisterClassExW(&wc)) return;
            registered = true;
        }
        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
        RECT frame{0, 0, S(352), S(network_ ? 410 : 116)};
        AdjustWindowRectExForDpi(&frame, style, FALSE, 0, dpi_);
        POINT pos = popupPosition(owner, frame.right - frame.left, frame.bottom - frame.top);
        hwnd_ = CreateWindowExW(0, L"PicoWispInfoWindow",
                                network_ ? tr(L"Network details",L"网络详情") : tr(L"About", L"关于"),
                                style, pos.x, pos.y, frame.right - frame.left, frame.bottom - frame.top,
                                nullptr, nullptr, instance_, this);
    }

    LRESULT handle(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_ERASEBKGND: return 1;
            case WM_DPICHANGED: {
                scale(HIWORD(wParam));
                const auto& r = *reinterpret_cast<RECT*>(lParam);
                DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
                RECT frame{0, 0, S(352), S(network_ ? 410 : 116)};
                AdjustWindowRectExForDpi(&frame, style, FALSE, 0, dpi_);
                SetWindowPos(hwnd, nullptr, r.left, r.top, frame.right - frame.left, frame.bottom - frame.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                if (network_) MoveWindow(link_, S(16), S(372), S(305), S(26), TRUE);
                else layoutAboutLinks();
                InvalidateRect(hwnd, nullptr, TRUE);
                return 0;
            }
            case WM_CREATE:
                if (network_) {
                    link_ = CreateWindowExW(0, WC_LINK, tr(L"<a>Copy performance report</a>", L"<a>复制性能报告</a>"),
                                            WS_CHILD | WS_VISIBLE | WS_TABSTOP, S(16), S(372), S(305), S(26), hwnd,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kReportLink)), instance_, nullptr);
                    SendMessageW(link_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
                    styleLink(link_);
                } else {
                    link_ = CreateWindowExW(0, WC_LINK, L"<a>GitHub</a>", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                            S(74), S(82), S(64), S(22), hwnd,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kGitHubLink)), instance_, nullptr);
                    notices_ = CreateWindowExW(0, WC_LINK, tr(L"<a>Licenses &amp; notices</a>", L"<a>许可与声明</a>"),
                                               WS_CHILD | WS_VISIBLE | WS_TABSTOP, S(150), S(82), S(170), S(22), hwnd,
                                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(kNoticesLink)), instance_, nullptr);
                    SendMessageW(link_, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
                    SendMessageW(notices_, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
                    styleLink(link_);
                    styleLink(notices_);
                    layoutAboutLinks();
                }
                return 0;
            case WM_PAINT: paint(hwnd); return 0;
            case WM_CTLCOLORSTATIC:
                SetBkColor(reinterpret_cast<HDC>(wParam), theme::kSurface);
                SetTextColor(reinterpret_cast<HDC>(wParam), theme::kAccent);
                return reinterpret_cast<LRESULT>(white_);
            case WM_NOTIFY: {
                auto* header = reinterpret_cast<NMHDR*>(lParam);
                if ((header->hwndFrom == link_ || header->hwndFrom == notices_) &&
                    (header->code == NM_CLICK || header->code == NM_RETURN)) {
                    if (network_) { copyReport(hwnd); return 0; }
                    if (header->hwndFrom == link_ && openGitHub) openGitHub();
                    else if (header->hwndFrom == notices_ && openNotices) openNotices();
                    return 0;
                }
                return 0;
            }
            case WM_COMMAND:
                if (LOWORD(wParam) == IDCANCEL) {
                    ShowWindow(hwnd, SW_HIDE);
                    return 0;
                }
                break;
            case WM_CLOSE:
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void paint(HWND hwnd) {
        PAINTSTRUCT ps{};
        HDC target = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        bool buffered = buffer_.ensure(target, client.right, client.bottom);
        HDC dc = buffered ? buffer_.dc : target;
        FillRect(dc, &client, white_);
        int saved = SaveDC(dc);
        if (network_) {
            const wchar_t* names[] = {L"Wi-Fi", L"IPv4", tr(L"Signal", L"信号"), tr(L"Proxy", L"代理"),
                                      tr(L"Listen address", L"监听地址"), tr(L"Browser", L"浏览器"),
                                      tr(L"Active clients", L"活动连接"), tr(L"Traffic", L"会话流量"), tr(L"Total traffic", L"累计流量"),
                                      tr(L"Firmware", L"固件版本"), tr(L"Est. uptime", L"预计运行时间"), tr(L"RX pool", L"接收池容量"),
                                      tr(L"Peak RX rings", L"接收环峰值"), tr(L"Peak USB queue", L"USB 队列峰值"),
                                      tr(L"lwIP free / total", L"网络堆剩余 / 总量"), tr(L"Min. free heap", L"历史最低剩余"),
                                      tr(L"Alloc failures", L"分配失败次数"), tr(L"Watchdog reset", L"本次看门狗重启")};
            static_assert(std::size(names) == std::tuple_size_v<decltype(rows_)>);
            SetBkMode(dc, TRANSPARENT);
            SelectObject(dc, fontBody_);
            for (int i = 0; i < static_cast<int>(std::size(rows_)); ++i) {
                int y = S(8 + 19 * i + (i >= 3 ? 10 : 0) + (i >= 9 ? 10 : 0));
                RECT label{S(16), y, S(136), y + S(19)}, value{S(138),y,client.right - S(16),y + S(19)};
                if (i == 3 || i == 9) {
                    RECT rule{label.left,y-S(6),value.right,y-S(6)+1}; FillRect(dc, &rule, divider_);
                }
                SetTextColor(dc, theme::kTextSecondary);
                DrawTextW(dc,names[i],-1,&label,DT_SINGLELINE | DT_VCENTER);
                SetTextColor(dc, theme::kText);
                DrawTextW(dc,rows_[i].c_str(),-1,&value,DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        } else {
            if (icon_) DrawIconEx(dc, S(16), S(17), icon_, S(46), S(46), 0, nullptr, DI_NORMAL);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, theme::kText);
            auto oldFont = SelectObject(dc, fontTitle_);
            constexpr UINT flags = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
            RECT title{S(74), S(14), S(226), S(41)};
            DrawTextW(dc, L"PicoWisp", -1, &title, flags);
            RECT badge{S(254), S(18), S(318), S(38)};
            theme::roundedBox(dc, badge, S(16), theme::kSecondaryHover, theme::kSecondaryHover);
            SelectObject(dc, fontSmall_);
            SetTextColor(dc, theme::kAccent);
            std::wstring version = L"v" + std::wstring(kAppVersion);
            DrawTextW(dc, version.c_str(), -1, &badge, flags | DT_CENTER);
            SelectObject(dc, fontBody_);
            SetTextColor(dc, theme::kTextSecondary);
            RECT subtitle{S(74), S(41), S(318), S(61)};
            DrawTextW(dc, tr(L"Wi-Fi proxy over USB for Pico 2 W", L"Pico 2 W 的 USB 无线代理"), -1, &subtitle, flags);
            SelectObject(dc, fontSmall_);
            RECT license{S(74), S(62), S(318), S(82)};
            DrawTextW(dc, L"MIT License   ·   © 2026 shadlc", -1, &license, flags);
            SelectObject(dc, oldFont);
        }
        RestoreDC(dc, saved);
        if (buffered) BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
        EndPaint(hwnd, &ps);
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        InfoWindow* self = nullptr;
        if (message == WM_NCCREATE) {
            auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<InfoWindow*>(createStruct->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<InfoWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->handle(hwnd, message, wParam, lParam);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    HINSTANCE instance_ = nullptr;
    int dpi_ = 96;
    HWND hwnd_ = nullptr;
    HWND link_ = nullptr;
    HWND notices_ = nullptr;
    bool network_ = false;
    PaintBuffer buffer_;
    std::array<std::wstring, 18> rows_;
    HFONT fontTitle_ = nullptr;
    HFONT fontBody_ = nullptr;
    HFONT fontSmall_ = nullptr;
    HBRUSH white_ = nullptr;
    HBRUSH divider_ = nullptr;
    HICON icon_ = nullptr;
};

class ConnectionsWindow {
    friend int runWindowChecks(App&);

public:
    enum : int { kTabActive = 391, kTabClosed = 392 };

    explicit ConnectionsWindow(HINSTANCE instance) : instance_(instance) {
        refreshTheme();
    }

    ~ConnectionsWindow() {
        if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
        for (HFONT font : {fontBody_, fontLabel_, fontLink_}) {
            if (font) DeleteObject(font);
        }
        if (surface_) DeleteObject(surface_);
        if (divider_) DeleteObject(divider_);
        if (accent_) DeleteObject(accent_);
        if (selection_) DeleteObject(selection_);
    }

    bool translate(MSG& message) const {
        return hwnd_ && IsWindowVisible(hwnd_) && IsDialogMessageW(hwnd_, &message);
    }

    bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

    void update(const std::shared_ptr<PicoSession>& session) {
        auto next = session ? session->activeConnections() : std::vector<ActiveConnection>{};
        auto finished = session ? session->closedConnections() : std::vector<ClosedConnection>{};
        auto identical = [](const ActiveConnection& a, const ActiveConnection& b) {
            return a.id == b.id && a.serial == b.serial && a.host == b.host && a.ip == b.ip &&
                   a.port == b.port && a.protocol == b.protocol && a.localAddress == b.localAddress &&
                   a.processName == b.processName && a.processPath == b.processPath &&
                   a.startedAt == b.startedAt && a.bytesUp == b.bytesUp && a.bytesDown == b.bytesDown;
        };
        bool changed = false;
        bool sameActive = next.size() == active_.size();
        for (const auto& item : next) {
            if (!sameActive) break;
            auto match = std::find_if(active_.begin(), active_.end(),
                                      [&](const ActiveConnection& existing) { return existing.serial == item.serial; });
            sameActive = match != active_.end() && identical(*match, item);
        }
        if (!sameActive) {
            active_ = std::move(next);
            changed = true;
        }
        for (const auto& entry : finished) {
            auto match = std::find_if(closed_.begin(), closed_.end(), [&](const ActiveConnection& existing) {
                return existing.serial == entry.connection.serial;
            });
            if (match == closed_.end()) {
                closed_.push_back(entry.connection);
                changed = true;
            } else if (!identical(*match, entry.connection)) {
                *match = entry.connection;
                changed = true;
            }
        }
        if (closed_.size() > kClosedHistory) {
            closed_.erase(closed_.begin(), closed_.begin() + static_cast<std::ptrdiff_t>(closed_.size() - kClosedHistory));
            changed = true;
        }
        if (!changed) return;
        sortRows();
        if (selectedSerial_ &&
            std::none_of(active_.begin(), active_.end(), [this](const ActiveConnection& row) {
                return row.serial == selectedSerial_;
            }) &&
            std::none_of(closed_.begin(), closed_.end(), [this](const ActiveConnection& row) {
                return row.serial == selectedSerial_;
            })) selectedSerial_ = 0;
        if (selectionValid_ &&
            (rowIndexFor(selectionAnchor_.serial) < 0 || rowIndexFor(selectionFocus_.serial) < 0))
            clearSelection();
        scrollTo(hwnd_, first_);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void show(HWND owner) {
        if (!hwnd_) create(owner);
        if (!hwnd_) return;
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        theme::titleBar(hwnd_);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
    }

    void close() {
        if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    }

    void refreshLanguage() {
        if (!hwnd_) return;
        SetWindowTextW(hwnd_, tr(L"Connection details", L"连接详情"));
        SetWindowTextW(GetDlgItem(hwnd_, kTabActive), tr(L"Active", L"活动"));
        SetWindowTextW(GetDlgItem(hwnd_, kTabClosed), tr(L"Closed", L"已关闭"));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void refreshTheme() {
        theme::replaceBrush(surface_, theme::kSurface);
        theme::replaceBrush(divider_, theme::kDivider);
        theme::replaceBrush(accent_, theme::kAccent);
        theme::replaceBrush(selection_, theme::kSelection);
        if (!hwnd_) return;
        SetWindowTheme(hwnd_, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        theme::titleBar(hwnd_);
        for (int id : {kTabActive, kTabClosed}) {
            HWND tab = GetDlgItem(hwnd_, id);
            if (tab) SetWindowTheme(tab, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        }
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    std::function<void(std::vector<uint64_t>)> closeConnections;
    std::function<void(const std::wstring&)> revealProcess;
    std::function<void(const std::wstring&)> copyText;

private:
    enum class Tab : uint8_t { Active, Closed };
    enum class SortColumn : uint8_t { Protocol, Process, LocalAddress, Host, TargetAddress, Started, Downloaded, Uploaded };

    struct Column {
        SortColumn key;
        const wchar_t* en;
        const wchar_t* zh;
        int weight;
        bool right;
    };

    static constexpr size_t kClosedHistory = 200;
    static constexpr int kProcessColumn = 3;
    static constexpr Column kColumns[] = {
        {SortColumn::Host, L"Host", L"主机", 126, false},
        {SortColumn::TargetAddress, L"Target address", L"目标地址", 150, false},
        {SortColumn::Protocol, L"Protocol", L"协议", 64, false},
        {SortColumn::Process, L"Process", L"进程", 112, false},
        {SortColumn::LocalAddress, L"Local address", L"本机地址", 124, false},
        {SortColumn::Started, L"Started", L"开始时间", 132, false},
        {SortColumn::Downloaded, L"Download", L"下载", 74, true},
        {SortColumn::Uploaded, L"Upload", L"上传", 66, true},
    };
    static constexpr int kColumnCount = static_cast<int>(sizeof(kColumns) / sizeof(kColumns[0]));
    static constexpr int kWindowWidth = 960;
    static constexpr int kWindowHeight = 480;
    static constexpr int kMinWindowWidth = 680;
    static constexpr int kMinWindowHeight = 240;
    static constexpr int kTableLeft = 8;
    static constexpr int kColumnGap = 8;
    static constexpr int kTabLeft = 12;
    static constexpr int kTabTop = 8;
    static constexpr int kTabWidth = 88;
    static constexpr int kTabHeight = 32;
    static constexpr int kTabGap = 4;
    static constexpr int kHeaderTop = 50;
    static constexpr int kHeaderBottom = 74;
    static constexpr int kRuleTop = 76;
    static constexpr int kRowTop = 86;
    static constexpr int kRowHeight = 26;
    int S(int value) const { return static_cast<int>(value * dpi_ / 96.0 + 0.5); }
    int columnWidth(int index) const { return columnWidth_[index]; }
    int columnLeft(int index) const { return columnLeft_[index]; }

    void layoutColumns() {
        int left = S(kTableLeft), gap = S(kColumnGap), totalWeight = 0;
        for (const Column& column : kColumns) totalWeight += column.weight;
        RECT client{};
        if (hwnd_) GetClientRect(hwnd_, &client);
        int content = std::max(0, static_cast<int>(client.right) - 2 * left - gap * (kColumnCount - 1));
        int used = 0, cumulative = 0;
        for (int i = 0; i < kColumnCount; ++i) {
            cumulative += kColumns[i].weight;
            int end = i == kColumnCount - 1
                          ? content
                          : static_cast<int>(static_cast<long long>(content) * cumulative / totalWeight);
            columnLeft_[i] = left;
            columnWidth_[i] = std::max(0, end - used);
            left += columnWidth_[i] + gap;
            used = end;
        }
    }

    struct TextPosition {
        uint64_t serial = 0;
        int column = -1;
        int offset = 0;
        bool operator==(const TextPosition& other) const {
            return serial == other.serial && column == other.column && offset == other.offset;
        }
    };

    int rowIndexFor(uint64_t serial) const {
        if (!serial) return -1;
        const auto& current = rows();
        for (size_t i = 0; i < current.size(); ++i) {
            if (current[i].serial == serial) return static_cast<int>(i);
        }
        return -1;
    }

    bool selectionOrdered(int& firstRow, int& lastRow, TextPosition& first, TextPosition& last) const {
        if (!selectionValid_ || selectionAnchor_.column < 0 || selectionAnchor_.column >= kColumnCount ||
            selectionFocus_.column < 0 || selectionFocus_.column >= kColumnCount) return false;
        firstRow = rowIndexFor(selectionAnchor_.serial);
        lastRow = rowIndexFor(selectionFocus_.serial);
        if (firstRow < 0 || lastRow < 0) return false;
        first = selectionAnchor_;
        last = selectionFocus_;
        auto after = [&](const TextPosition& a, int ar, const TextPosition& b, int br) {
            if (ar != br) return ar > br;
            if (a.column != b.column) return a.column > b.column;
            return a.offset > b.offset;
        };
        if (after(first, firstRow, last, lastRow)) {
            std::swap(first, last);
            std::swap(firstRow, lastRow);
        }
        return true;
    }

    bool selectedRange(int row, int column, int& begin, int& end) const {
        int firstRow = -1, lastRow = -1;
        TextPosition first, last;
        if (!selectionOrdered(firstRow, lastRow, first, last)) return false;
        if (row < firstRow || row > lastRow) return false;
        int length = static_cast<int>(cellText(rows()[static_cast<size_t>(row)], kColumns[column].key).size());
        if (row == firstRow && (column < first.column || (firstRow == lastRow && column > last.column))) return false;
        if (row == lastRow && column > last.column) return false;
        if (row == firstRow && firstRow != lastRow && column < first.column) return false;
        begin = row == firstRow && column == first.column ? std::clamp(first.offset, 0, length) : 0;
        end = row == lastRow && column == last.column ? std::clamp(last.offset, 0, length) : length;
        return end > begin;
    }

    std::wstring selectedText() const {
        int firstRow = -1, lastRow = -1;
        TextPosition first, last;
        if (!selectionOrdered(firstRow, lastRow, first, last)) return {};
        const auto& current = rows();
        std::wstring text;
        for (int row = firstRow; row <= lastRow; ++row) {
            if (row > firstRow) text += L'\n';
            int firstColumn = row == firstRow ? first.column : 0;
            int lastColumn = row == lastRow ? last.column : kColumnCount - 1;
            for (int column = firstColumn; column <= lastColumn; ++column) {
                std::wstring cell = cellText(current[static_cast<size_t>(row)], kColumns[column].key);
                if (column > firstColumn) text += L'\t';
                int begin = row == firstRow && column == first.column ? first.offset : 0;
                int end = row == lastRow && column == last.column ? last.offset : static_cast<int>(cell.size());
                begin = std::clamp(begin, 0, static_cast<int>(cell.size()));
                end = std::clamp(end, 0, static_cast<int>(cell.size()));
                if (end > begin) text.append(cell, static_cast<size_t>(begin), static_cast<size_t>(end - begin));
            }
        }
        return text;
    }

    void clearSelection() {
        selectionValid_ = false;
        selectionAnchor_ = {};
        selectionFocus_ = {};
    }

    HFONT cellFont(const ActiveConnection& connection, int column) const {
        const Column& entry = kColumns[column];
        return entry.key == SortColumn::Process && !connection.processPath.empty() ? fontLink_ : fontBody_;
    }

    int textIndexAt(const ActiveConnection& connection, int column, int px) const {
        std::wstring text = cellText(connection, kColumns[column].key);
        int left = columnLeft(column);
        if (px <= left) return 0;
        HDC dc = GetDC(hwnd_);
        HGDIOBJ previous = SelectObject(dc, cellFont(connection, column));
        SIZE full{};
        int offset = 0;
        if (kColumns[column].right &&
            GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &full)) {
            offset = std::max(0, columnWidth(column) - static_cast<int>(full.cx));
        }
        int index = 0, previousWidth = 0;
        for (int i = 1; i <= static_cast<int>(text.size()) && px > left + offset; ++i) {
            SIZE extent{};
            if (!GetTextExtentPoint32W(dc, text.c_str(), i, &extent)) break;
            if (px < left + offset + (previousWidth + extent.cx) / 2) break;
            previousWidth = extent.cx;
            index = i;
        }
        SelectObject(dc, previous);
        ReleaseDC(hwnd_, dc);
        return index;
    }

    void copySelectedText() {
        std::wstring text = selectedText();
        if (text.empty()) return;
        if (copyText) {
            copyText(text);
            return;
        }
        if (!OpenClipboard(hwnd_)) return;
        EmptyClipboard();
        SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (block) {
            void* target = GlobalLock(block);
            if (target) {
                std::memcpy(target, text.c_str(), bytes);
                GlobalUnlock(block);
                if (!SetClipboardData(CF_UNICODETEXT, block)) GlobalFree(block);
            } else {
                GlobalFree(block);
            }
        }
        CloseClipboard();
    }

    std::vector<ActiveConnection>& rows() { return tab_ == Tab::Active ? active_ : closed_; }
    const std::vector<ActiveConnection>& rows() const { return tab_ == Tab::Active ? active_ : closed_; }

    int visibleRows() const {
        RECT client{};
        if (hwnd_) GetClientRect(hwnd_, &client);
        return std::max(1, (static_cast<int>((hwnd_ ? client.bottom : S(kWindowHeight))) - S(kRowTop) - S(16)) /
                               S(kRowHeight));
    }

    void scale(int dpi) {
        if (dpi == dpi_ && fontBody_) return;
        dpi_ = dpi;
        if (fontBody_) DeleteObject(fontBody_);
        if (fontLabel_) DeleteObject(fontLabel_);
        if (fontLink_) DeleteObject(fontLink_);
        fontBody_ = theme::createFont(dpi_, 93, FW_NORMAL);
        fontLabel_ = theme::createFont(dpi_, 90, FW_SEMIBOLD);
        LOGFONTW linkFont{};
        GetObjectW(fontBody_, sizeof(linkFont), &linkFont);
        linkFont.lfUnderline = TRUE;
        fontLink_ = CreateFontIndirectW(&linkFont);
    }

    HWND makeTab(HWND hwnd, int id, const wchar_t* text) const {
        return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 0,
                               hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    }

    void layoutTabs(HWND hwnd) const {
        for (int i = 0; i < 2; ++i) {
            HWND tab = GetDlgItem(hwnd, i == 0 ? kTabActive : kTabClosed);
            if (!tab) continue;
            MoveWindow(tab, S(kTabLeft + i * (kTabWidth + kTabGap)), S(kTabTop), S(kTabWidth), S(kTabHeight), TRUE);
            SendMessageW(tab, WM_SETFONT, reinterpret_cast<WPARAM>(fontLabel_), TRUE);
        }
    }

    void create(HWND owner) {
        static bool registered = false;
        if (!registered) {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &ConnectionsWindow::windowProc;
            wc.hInstance = instance_;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hIcon = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                                    GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
            wc.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                                      GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
            wc.lpszClassName = L"PicoWispConnectionsWindow";
            if (!RegisterClassExW(&wc)) return;
            registered = true;
        }
        HWND anchor = owner ? owner : GetDesktopWindow();
        scale(GetDpiForWindow(anchor));
        int width = S(kWindowWidth), height = S(kWindowHeight);
        bool anchored = IsWindowVisible(anchor) && !IsIconic(anchor);
        HMONITOR display = anchored ? MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST)
                                    : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO monitor{sizeof(monitor)};
        if (GetMonitorInfoW(display, &monitor)) {
            width = std::min<LONG>(width, monitor.rcWork.right - monitor.rcWork.left);
            height = std::min<LONG>(height, monitor.rcWork.bottom - monitor.rcWork.top);
        }
        POINT pos = popupPosition(anchor, width, height);
        hwnd_ = CreateWindowExW(0, L"PicoWispConnectionsWindow",
                                tr(L"Connection details", L"连接详情"),
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VSCROLL,
                                pos.x, pos.y, width, height, nullptr,
                                nullptr, instance_, this);
        if (hwnd_) {
            SetWindowTheme(hwnd_, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
            ShowScrollBar(hwnd_, SB_VERT, FALSE);
            vbarShown_ = false;
            scrollTo(hwnd_, first_);
        }
    }

    // The vertical scrollbar narrows the client area, so columns are laid out again after it appears.
    void scrollTo(HWND hwnd, int first) {
        if (!hwnd) return;
        first_ = first;
        for (int pass = 0; pass < 4; ++pass) {
            layoutColumns();
            bool needVertical = static_cast<int>(rows().size()) > visibleRows();
            if (needVertical != vbarShown_) {
                ShowScrollBar(hwnd, SB_VERT, needVertical);
                vbarShown_ = needVertical;
                continue;
            }
            break;
        }
        int page = visibleRows();
        int count = static_cast<int>(rows().size());
        first = std::clamp(first_, 0, std::max(0, count - page));
        first_ = first;
        SCROLLINFO vertical{sizeof(vertical), SIF_RANGE | SIF_PAGE | SIF_POS, 0, std::max(0, count - 1),
                            static_cast<UINT>(page), first};
        SetScrollInfo(hwnd, SB_VERT, &vertical, TRUE);
    }

    static int compareText(const std::wstring& a, const std::wstring& b) {
        int result = CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                          static_cast<int>(b.size()), TRUE);
        return result == CSTR_LESS_THAN ? -1 : result == CSTR_GREATER_THAN ? 1 : 0;
    }

    static int compareIpv4(const std::string& a, const std::string& b) {
        in_addr left{}, right{};
        bool hasLeft = InetPtonA(AF_INET, a.c_str(), &left) == 1;
        bool hasRight = InetPtonA(AF_INET, b.c_str(), &right) == 1;
        if (hasLeft != hasRight) return hasLeft ? -1 : 1;
        if (!hasLeft) return 0;
        uint32_t x = ntohl(left.S_un.S_addr), y = ntohl(right.S_un.S_addr);
        return x < y ? -1 : x > y ? 1 : 0;
    }

    int compareColumn(const ActiveConnection& a, const ActiveConnection& b, SortColumn column) const {
        switch (column) {
            case SortColumn::Protocol:
                return compareText(tunnelProtocolName(a.protocol), tunnelProtocolName(b.protocol));
            case SortColumn::Process: return compareText(a.processName, b.processName);
            case SortColumn::LocalAddress: return compareText(a.localAddress, b.localAddress);
            case SortColumn::Host: return compareText(utf8ToWide(a.host), utf8ToWide(b.host));
            case SortColumn::TargetAddress: {
                int order = compareIpv4(a.ip, b.ip);
                if (order != 0) return order;
                return a.port < b.port ? -1 : a.port > b.port ? 1 : 0;
            }
            case SortColumn::Started:
                return a.startedAt < b.startedAt ? -1 : a.startedAt > b.startedAt ? 1 : 0;
            case SortColumn::Downloaded: return a.bytesDown < b.bytesDown ? -1 : a.bytesDown > b.bytesDown ? 1 : 0;
            case SortColumn::Uploaded: return a.bytesUp < b.bytesUp ? -1 : a.bytesUp > b.bytesUp ? 1 : 0;
        }
        return 0;
    }

    void sortRows() {
        auto less = [this](const ActiveConnection& a, const ActiveConnection& b) {
            int order = compareColumn(a, b, sort_);
            if (order != 0) return descending_ ? order > 0 : order < 0;
            return a.serial < b.serial;
        };
        std::sort(active_.begin(), active_.end(), less);
        std::sort(closed_.begin(), closed_.end(), less);
    }

    void sortBy(SortColumn column) {
        clearSelection();
        if (sort_ == column) {
            descending_ = !descending_;
        } else {
            sort_ = column;
            descending_ = column == SortColumn::Started || column == SortColumn::Downloaded ||
                          column == SortColumn::Uploaded;
        }
        first_ = 0;
        sortRows();
        int selectedRow = rowIndexFor(selectedSerial_);
        if (selectedRow >= 0) first_ = std::max(0, selectedRow - visibleRows() + 1);
        scrollTo(hwnd_, first_);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void selectTab(Tab tab) {
        if (tab_ == tab) return;
        tab_ = tab;
        clearSelection();
        first_ = 0;
        scrollTo(hwnd_, first_);
        if (!hwnd_) return;
        for (int id : {kTabActive, kTabClosed}) {
            if (HWND button = GetDlgItem(hwnd_, id)) InvalidateRect(button, nullptr, TRUE);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    int headerAt(int px, int py) const {
        if (py < S(kHeaderTop - 4) || py >= S(kHeaderBottom)) return -1;
        for (int i = 0; i < kColumnCount; ++i) {
            int left = columnLeft(i);
            if (px >= left && px < left + columnWidth(i)) return i;
        }
        return -1;
    }

    struct CellHit {
        int row = -1;
        int column = -1;
    };

    CellHit cellAt(int px, int py) const {
        if (!hwnd_ || py < S(kRowTop)) return {};
        int row = (py - S(kRowTop)) / S(kRowHeight);
        const auto& current = rows();
        if (row < 0 || row >= visibleRows() || first_ + row >= static_cast<int>(current.size())) return {};
        for (int column = 0; column < kColumnCount; ++column) {
            int left = columnLeft(column);
            if (px >= left && px < left + columnWidth(column)) return {first_ + row, column};
        }
        return {};
    }

    TextPosition positionAt(int px, int py) const {
        const auto& current = rows();
        if (current.empty() || first_ >= static_cast<int>(current.size())) return {};
        int row = (py - S(kRowTop)) / std::max(1, S(kRowHeight));
        row = std::clamp(row, 0, std::min(visibleRows() - 1, static_cast<int>(current.size()) - 1 - first_));
        const ActiveConnection& connection = current[static_cast<size_t>(first_ + row)];
        int column = kColumnCount - 1;
        for (int i = 0; i < kColumnCount; ++i) {
            if (px < columnLeft(i) + columnWidth(i)) { column = i; break; }
        }
        return TextPosition{connection.serial, column, textIndexAt(connection, column, px)};
    }

    LPCWSTR cursorAt(int px, int py) const {
        if (headerAt(px, py) >= 0) return IDC_HAND;
        if (cellAt(px, py).row >= 0) return IDC_IBEAM;
        return IDC_ARROW;
    }

    static void revealInExplorer(HWND owner, const std::wstring& path) {
        std::wstring arguments = L"/select,\"" + path + L"\"";
        ShellExecuteW(owner, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
    }

    static std::wstring startedText(std::chrono::system_clock::time_point startedAt) {
        if (startedAt.time_since_epoch().count() == 0) return L"\u2014";
        std::tm local{};
        std::time_t seconds = std::chrono::system_clock::to_time_t(startedAt);
        if (localtime_s(&local, &seconds) != 0) return L"\u2014";
        wchar_t text[32]{};
        if (wcsftime(text, _countof(text), L"%Y-%m-%d %H:%M:%S", &local) == 0) return L"\u2014";
        return text;
    }

    static std::wstring cellText(const ActiveConnection& connection, SortColumn column) {
        switch (column) {
            case SortColumn::Protocol: return tunnelProtocolName(connection.protocol);
            case SortColumn::Process:
                return connection.processName.empty() ? L"\u2014" : connection.processName;
            case SortColumn::LocalAddress:
                return connection.localAddress.empty() ? L"\u2014" : connection.localAddress;
            case SortColumn::Host: return utf8ToWide(connection.host);
            case SortColumn::TargetAddress:
                return connection.ip.empty() ? L"\u2014" : utf8ToWide(connection.ip) + L":" + std::to_wstring(connection.port);
            case SortColumn::Started: return startedText(connection.startedAt);
            case SortColumn::Downloaded: return formatBytes(connection.bytesDown);
            case SortColumn::Uploaded: return formatBytes(connection.bytesUp);
        }
        return {};
    }

    LRESULT handle(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                makeTab(hwnd, kTabActive, tr(L"Active", L"活动"));
                makeTab(hwnd, kTabClosed, tr(L"Closed", L"已关闭"));
                layoutTabs(hwnd);
                return 0;
            case WM_GETMINMAXINFO: {
                auto* bounds = reinterpret_cast<MINMAXINFO*>(lParam);
                bounds->ptMinTrackSize.x = S(kMinWindowWidth);
                bounds->ptMinTrackSize.y = S(kMinWindowHeight);
                return 0;
            }
            case WM_SIZE:
                if (wParam != SIZE_MINIMIZED) {
                    layoutTabs(hwnd);
                    scrollTo(hwnd, first_);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_DPICHANGED: {
                scale(HIWORD(wParam));
                const auto& r = *reinterpret_cast<RECT*>(lParam);
                SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                layoutTabs(hwnd);
                scrollTo(hwnd, first_);
                InvalidateRect(hwnd, nullptr, TRUE);
                return 0;
            }
            case WM_SETCURSOR:
                if (reinterpret_cast<HWND>(wParam) == hwnd && LOWORD(lParam) == HTCLIENT) {
                    POINT point{};
                    GetCursorPos(&point);
                    ScreenToClient(hwnd, &point);
                    SetCursor(LoadCursorW(nullptr, cursorAt(point.x, point.y)));
                    return TRUE;
                }
                break;
            case WM_CONTEXTMENU: {
                if (tab_ != Tab::Active || active_.empty() || !closeConnections) return 0;
                POINT point{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                POINT local = point;
                ScreenToClient(hwnd, &local);
                int row = cellAt(local.x, local.y).row;
                if (row < 0) return 0;
                uint64_t target = active_[row].serial;
                std::vector<uint64_t> serials;
                for (const auto& item : active_) serials.push_back(item.serial);
                HMENU menu = CreatePopupMenu();
                if (!menu) return 0;
                AppendMenuW(menu, MF_STRING, 1, tr(L"Close connection", L"关闭此连接"));
                AppendMenuW(menu, MF_STRING, 2, tr(L"Close all connections", L"关闭全部连接"));
                menuSerial_ = target;
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                             point.x, point.y, 0, hwnd, nullptr);
                menuSerial_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
                DestroyMenu(menu);
                if (command == 1) closeConnections({target});
                if (command == 2) closeConnections(std::move(serials));
                return 0;
            }
            case WM_LBUTTONDOWN: {
                int x = static_cast<short>(LOWORD(lParam));
                int y = static_cast<short>(HIWORD(lParam));
                int header = headerAt(x, y);
                if (header >= 0) {
                    sortBy(kColumns[header].key);
                    return 0;
                }
                CellHit hit = cellAt(x, y);
                if (hit.row >= 0) {
                    const ActiveConnection& connection = rows()[static_cast<size_t>(hit.row)];
                    clearSelection();
                    selectedSerial_ = connection.serial;
                    pressCell_ = true;
                    pressDragged_ = false;
                    pressPosition_ = TextPosition{connection.serial, hit.column,
                                                  textIndexAt(connection, hit.column, x)};
                    pressX_ = x;
                    pressY_ = y;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    clearSelection();
                    selectedSerial_ = 0;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_MOUSEMOVE: {
                if (!pressCell_) break;
                int x = static_cast<short>(LOWORD(lParam));
                int y = static_cast<short>(HIWORD(lParam));
                if (!pressDragged_ && (wParam & MK_LBUTTON) &&
                    (std::abs(x - pressX_) >= S(4) || std::abs(y - pressY_) >= S(4))) {
                    pressDragged_ = true;
                    selectedSerial_ = 0;
                    selectionValid_ = true;
                    selectionAnchor_ = selectionFocus_ = pressPosition_;
                }
                if (pressDragged_) {
                    selectionFocus_ = positionAt(x, y);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                if (!pressCell_) break;
                bool dragged = pressDragged_;
                int column = pressPosition_.column;
                uint64_t serial = pressPosition_.serial;
                pressCell_ = false;
                pressDragged_ = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (dragged) {
                    if (selectedText().empty()) clearSelection();
                } else if (column == kProcessColumn) {
                    auto match = std::find_if(rows().begin(), rows().end(),
                                              [serial](const ActiveConnection& c) { return c.serial == serial; });
                    if (match != rows().end() && !match->processPath.empty()) {
                        clearSelection();
                        std::wstring path = match->processPath;
                        if (revealProcess) revealProcess(path);
                        else revealInExplorer(hwnd, path);
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_CAPTURECHANGED:
                pressCell_ = false;
                pressDragged_ = false;
                pressPosition_ = {};
                return 0;
            case WM_DRAWITEM: {
                auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                if (item.CtlID == kTabActive || item.CtlID == kTabClosed) {
                    drawTab(item);
                    return TRUE;
                }
                break;
            }
            case WM_VSCROLL: {
                SCROLLINFO info{sizeof(info), SIF_TRACKPOS};
                int first = first_;
                switch (LOWORD(wParam)) {
                    case SB_LINEUP: --first; break;
                    case SB_LINEDOWN: ++first; break;
                    case SB_PAGEUP: first -= visibleRows(); break;
                    case SB_PAGEDOWN: first += visibleRows(); break;
                    case SB_TOP: first = 0; break;
                    case SB_BOTTOM: first = static_cast<int>(rows().size()); break;
                    case SB_THUMBTRACK:
                    case SB_THUMBPOSITION:
                        if (GetScrollInfo(hwnd, SB_VERT, &info)) first = info.nTrackPos;
                        break;
                    default: return 0;
                }
                scrollTo(hwnd, first);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_MOUSEWHEEL: {
                int lines = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
                scrollTo(hwnd, first_ - lines * 3);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_KEYDOWN: {
                if ((GetKeyState(VK_CONTROL) & 0x8000) && (wParam == 'C' || wParam == VK_INSERT)) {
                    copySelectedText();
                    return 0;
                }
                int first = first_;
                if (wParam == VK_UP) --first;
                else if (wParam == VK_DOWN) ++first;
                else if (wParam == VK_PRIOR) first -= visibleRows();
                else if (wParam == VK_NEXT) first += visibleRows();
                else if (wParam == VK_HOME) first = 0;
                else if (wParam == VK_END) first = static_cast<int>(rows().size());
                else break;
                scrollTo(hwnd, first);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_COPY:
                copySelectedText();
                return 0;
            case WM_PAINT: paint(hwnd); return 0;
            case WM_COMMAND:
                if (LOWORD(wParam) == kTabActive) {
                    selectTab(Tab::Active);
                    return 0;
                }
                if (LOWORD(wParam) == kTabClosed) {
                    selectTab(Tab::Closed);
                    return 0;
                }
                if (LOWORD(wParam) == IDCANCEL) {
                    ShowWindow(hwnd, SW_HIDE);
                    return 0;
                }
                break;
            case WM_CLOSE:
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void drawTab(const DRAWITEMSTRUCT& item) const {
        bool active = (tab_ == Tab::Active ? kTabActive : kTabClosed) == static_cast<int>(item.CtlID);
        bool pressed = (item.itemState & ODS_SELECTED) != 0;
        bool hot = (item.itemState & ODS_HOTLIGHT) != 0;
        COLORREF background = pressed ? theme::kSecondaryPressed : hot ? theme::kSecondaryHover : theme::kSurface;
        HBRUSH brush = CreateSolidBrush(background);
        FillRect(item.hDC, &item.rcItem, brush);
        DeleteObject(brush);
        if (active) {
            RECT marker = item.rcItem;
            marker.top = marker.bottom - S(2);
            InflateRect(&marker, -S(8), 0);
            FillRect(item.hDC, &marker, accent_);
        }
        wchar_t text[64]{};
        GetWindowTextW(item.hwndItem, text, static_cast<int>(std::size(text)));
        int oldMode = SetBkMode(item.hDC, TRANSPARENT);
        COLORREF oldColor = SetTextColor(item.hDC, active ? theme::kAccent : theme::kTextSecondary);
        HGDIOBJ oldFont = SelectObject(item.hDC, fontLabel_);
        RECT bounds = item.rcItem;
        DrawTextW(item.hDC, text, -1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(item.hDC, oldFont);
        SetTextColor(item.hDC, oldColor);
        SetBkMode(item.hDC, oldMode);
        if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0) {
            RECT focus = item.rcItem;
            InflateRect(&focus, -S(3), -S(3));
            DrawFocusRect(item.hDC, &focus);
        }
    }

    void paint(HWND hwnd) {
        PAINTSTRUCT ps{};
        HDC target = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        bool buffered = buffer_.ensure(target, client.right, client.bottom);
        HDC dc = buffered ? buffer_.dc : target;
        FillRect(dc, &client, surface_);
        SetBkMode(dc, TRANSPARENT);
        SelectObject(dc, fontLabel_);
        for (int i = 0; i < kColumnCount; ++i) {
            const Column& column = kColumns[i];
            std::wstring label = tr(column.en, column.zh);
            if (column.key == sort_) label += descending_ ? L" \u25BC" : L" \u25B2";
            RECT cell{columnLeft(i), S(kHeaderTop), columnLeft(i) + columnWidth(i), S(kHeaderBottom)};
            SetTextColor(dc, column.key == sort_ ? theme::kText : theme::kTextSecondary);
            DrawTextW(dc, label.c_str(), -1, &cell,
                      (column.right ? DT_RIGHT : DT_LEFT) | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        RECT rule{S(kTableLeft), S(kRuleTop), client.right - S(kTableLeft), S(kRuleTop) + std::max(1, S(1))};
        FillRect(dc, &rule, divider_);
        const auto& current = rows();
        if (current.empty()) {
            RECT empty{S(16), S(kRowTop), client.right - S(16), client.bottom - S(16)};
            SelectObject(dc, fontBody_);
            DrawTextW(dc, tr(tab_ == Tab::Active ? L"No active connections" : L"No closed connections",
                             tab_ == Tab::Active ? L"暂无活动连接" : L"暂无已关闭连接"),
                      -1, &empty, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        } else {
            SelectObject(dc, fontBody_);
            int page = visibleRows();
            for (int row = 0; row < page && first_ + row < static_cast<int>(current.size()); ++row) {
                const auto& connection = current[static_cast<size_t>(first_ + row)];
                int y = S(kRowTop + row * kRowHeight);
                if (connection.serial == (menuSerial_ ? menuSerial_ : selectedSerial_)) {
                    RECT highlight{rule.left, y, rule.right, S(kRowTop + (row + 1) * kRowHeight)};
                    FillRect(dc, &highlight, selection_);
                }
                for (int i = 0; i < kColumnCount; ++i) {
                    const Column& column = kColumns[i];
                    RECT cell{columnLeft(i), y, columnLeft(i) + columnWidth(i), y + S(24)};
                    std::wstring text = cellText(connection, column.key);
                    UINT format = (column.right ? DT_RIGHT : DT_LEFT) | DT_SINGLELINE | DT_VCENTER |
                                  DT_END_ELLIPSIS | DT_NOPREFIX;
                    bool link = column.key == SortColumn::Process && !connection.processPath.empty();
                    SetTextColor(dc, link ? theme::kAccent : theme::kText);
                    SelectObject(dc, cellFont(connection, i));
                    int begin = 0, end = 0;
                    if (selectedRange(first_ + row, i, begin, end)) {
                        SIZE full{}, prefix{}, selected{};
                        int offset = 0;
                        if (column.right && GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &full)) {
                            offset = std::max(0, columnWidth(i) - static_cast<int>(full.cx));
                        }
                        if (GetTextExtentPoint32W(dc, text.c_str(), end, &selected) &&
                            (begin == 0 || GetTextExtentPoint32W(dc, text.c_str(), begin, &prefix))) {
                            int available = std::max(0, columnWidth(i) - offset);
                            int start = cell.left + offset + std::min<int>(prefix.cx, available);
                            int finish = cell.left + offset + std::min<int>(selected.cx, available);
                            if (finish > start) {
                                RECT mark{start, cell.top + 1, finish, cell.bottom - 1};
                                FillRect(dc, &mark, selection_);
                            }
                        }
                    }
                    DrawTextW(dc, text.c_str(), -1, &cell, format);
                }
            }
        }
        if (buffered) BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
        EndPaint(hwnd, &ps);
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        ConnectionsWindow* self = nullptr;
        if (message == WM_NCCREATE) {
            auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<ConnectionsWindow*>(createStruct->lpCreateParams);
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<ConnectionsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->handle(hwnd, message, wParam, lParam);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    HINSTANCE instance_ = nullptr;
    int dpi_ = 96;
    HWND hwnd_ = nullptr;
    Tab tab_ = Tab::Active;
    int first_ = 0;
    bool vbarShown_ = false;
    int columnLeft_[kColumnCount]{};
    int columnWidth_[kColumnCount]{};
    SortColumn sort_ = SortColumn::Started;
    bool descending_ = true;
    std::vector<ActiveConnection> active_;
    std::vector<ActiveConnection> closed_;
    HFONT fontBody_ = nullptr;
    HFONT fontLabel_ = nullptr;
    HFONT fontLink_ = nullptr;
    HBRUSH surface_ = nullptr;
    HBRUSH divider_ = nullptr;
    HBRUSH accent_ = nullptr;
    HBRUSH selection_ = nullptr;
    uint64_t menuSerial_ = 0;
    bool selectionValid_ = false;
    uint64_t selectedSerial_ = 0;
    TextPosition selectionAnchor_;
    TextPosition selectionFocus_;
    bool pressCell_ = false;
    bool pressDragged_ = false;
    TextPosition pressPosition_;
    int pressX_ = 0;
    int pressY_ = 0;
    PaintBuffer buffer_;
};

class App {
    friend int runWindowChecks(App&);
public:
    explicit App(HINSTANCE instance) : instance_(instance) {}
    ~App();

    bool create(int showCommand);
    int run();

private:
    int S(int value) const { return static_cast<int>(value * scale_ + 0.5); }
    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    void createResources();
    void updateBrushes();
    void refreshTheme();
    void scaleFonts(int dpi);
    void releaseResources();
    void createControls();
    void localizeControls();
    void refreshLanguage();
    void layout();
    void updatePageVisibility();
    void setPage(Page page);
    void paint();
    int prompt(HWND owner, const wchar_t* text, const wchar_t* title, UINT flags);
    void drawButton(const DRAWITEMSTRUCT& item);
    void drawNetworkItem(const DRAWITEMSTRUCT& item);
    HBRUSH colorControl(HDC dc, HWND control);
    void refreshPorts();
    void probeWifiStatus();
    void updateUiState();
    void updateProxyInfo();
    void updateProxyStats();
    void updateDetails();
    void updateConnections();
    void drawTraffic(HDC dc);
    void populatePicoSettings(const PicoSettings* imported = nullptr);
    void transferSettings(bool restore);
    void refreshProfiles(bool force = false);
    std::vector<std::string> profiles_;
    HWND backup_ = nullptr, restore_ = nullptr;
    void appendLog(const std::wstring& message);
    void queueLog(const std::wstring& message);
    void drainPendingLogs();
    void launchWorker(std::function<void()> work);
    void pushResult(WorkResult result);
    void processResults();
    void processLost();
    void dropSession(const std::wstring& reason);
    void connectClicked();
    void disconnectSerial();
    void scanClicked();
    void networkClicked(int index);
    void wifiDisconnectClicked();
    void proxyClicked();
    void browserClicked();
    void closeBrowser();
    void startListener(ProxyServer& server);
    bool canBootsel() const {
        return !exiting_ && !serialBusy_ && !wifiCommandBusy_ && !picoBusy_ && !proxyBusy_ &&
               session_ && session_->isOpen();
    }
    bool canBrowse() const;
    void retireStats(std::unique_ptr<ProxyServer> server);
    ProxyServer::Stats retired_{};
    std::unique_ptr<ProxyServer> browserProxy_;
    void stopProxy(const std::wstring& reason);
    bool canStartProxy() const;
    void populateNetworks(bool scanned);
    void clearNetworks();

    void createWifiDialog(const std::wstring& ssid, bool manual, bool openNetwork, bool saved = false);
    void destroyWifiDialog();
    void wifiDialogConnect();
    void showWifiPassword(bool reveal);
    void enableWifiDialogInputs(bool enable);
    LRESULT handleWifiDialogMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK wifiDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    std::wstring selectedPort() const;

    bool picoInputsEditable() const;

    void addTrayIcon();
    void removeTrayIcon();
    void updateTrayIcon();
    struct MenuRow { UINT id; std::wstring label; bool enabled; int top, bottom; };
    std::vector<MenuRow> commands_;
    HWND popup_ = nullptr;
    PaintBuffer menuBuffer_;
    HWND dropOwner_ = nullptr;
    int hotCommand_ = -1, firstRow_ = 0, pageRows_ = 0, selectedRow_ = -1;
    bool menuPressed_ = false;
    int thumbOffset_ = -1;
    POINT menuCursor_{};
    static LRESULT CALLBACK menuProc(HWND, UINT, WPARAM, LPARAM);
    void showTrayMenu(HWND anchor = nullptr, bool dropdown = false);
    void onTrayCommand(UINT command);
    void saveSamples();
    bool recording_ = false;
    uint64_t recordedThrough_ = 0, recordedGeneration_ = 0;
    std::wstring capturePath_;
    void onTrayMessage(LPARAM event);
    void showMainWindow();
    void hideToTray();
    void requestExit();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    double scale_ = 1.0;
    int dpi_ = 96;
    int comboClosedHeight_ = 0;
    UINT taskbarCreatedMessage_ = 0;
    Page page_ = Page::Home;
    bool mini_ = false;
    Page fullPage_ = Page::Home;
    WINDOWPLACEMENT fullPlacement_{sizeof(WINDOWPLACEMENT)};
    static constexpr int miniWidth = 158, miniHeight = 46;
    void toggleMini();

    HWND tabHome_ = nullptr;
    HWND tabSettings_ = nullptr;

    HWND serialLabel_ = nullptr;
    HWND portCombo_ = nullptr;
    HWND refreshButton_ = nullptr;
    HWND connectButton_ = nullptr;
    HWND menuButton_ = nullptr;
    HWND connectionLabel_ = nullptr;
    HWND wifiHeading_ = nullptr;
    HWND wifiStatusLabel_ = nullptr;
    HWND scanButton_ = nullptr;
    HWND wifiDisconnectButton_ = nullptr;
    HWND networkView_ = nullptr, networkBar_ = nullptr;
    HWND listenLabel_ = nullptr;
    HWND portLabel_ = nullptr;
    HWND proxyAddressEdit_ = nullptr;
    HWND proxyPortEdit_ = nullptr;
    HWND proxyInfoLabel_ = nullptr;
    HWND group_ = nullptr, action_ = nullptr, reset_ = nullptr, note_ = nullptr;
    HWND clearHistory_ = nullptr, clearCache_ = nullptr;
    HWND pref_[p::Count]{}, prefLabel_[p::Count]{};
    int groupIndex_ = p::General;
    bool manualOff_ = false, proxyOff_ = false, resumeProxy_ = false, attempted_ = false, usbLost_ = false;
    uint64_t downTotal_ = 0, upTotal_ = 0;
    void autoConnect();
    void changePref(int i);
    void saveEndpoint();
    void saveTotals();
    HWND autoStartCheck_ = nullptr;

    HWND proxyStatsLabel_ = nullptr;
    HWND trafficStatsLabel_ = nullptr;
    RECT trafficRect_{};
    struct Rates { uint64_t down, up; };
    std::deque<Rates> traffic_;
    ProxyServer::Stats lastStats_{};
    ULONGLONG lastSample_ = 0;

    HWND settingLabels_[FieldCount]{};
    HWND inputs_[FieldCount]{};
    RECT inputRects_[FieldCount]{};
    void savePicoSettings();
    HWND picoSaveButton_ = nullptr;
    HWND picoMessageLabel_ = nullptr;

    HWND logEdit_ = nullptr, logBar_ = nullptr;

    HWND wifiDialog_ = nullptr;
    HWND wifiDlgSsidLabel_ = nullptr;
    HWND wifiDlgSsid_ = nullptr;
    HWND wifiDlgPasswordLabel_ = nullptr;
    HWND wifiDlgPassword_ = nullptr;
    HWND wifiDlgShow_ = nullptr;
    HWND wifiDlgStatus_ = nullptr;
    HWND wifiDlgConnect_ = nullptr;
    HWND wifiDlgCancel_ = nullptr;
    HWND wifiDlgSlot_ = nullptr;
    std::string wifiDlgExpectedSsid_;
    bool wifiDlgManual_ = false;
    bool wifiDlgConnecting_ = false;
    bool wifiDlgSawConnecting_ = false;

    HFONT fontBody_ = nullptr;
    HFONT fontHeading_ = nullptr;
    HFONT fontSmall_ = nullptr;
    HFONT fontLabel_ = nullptr;
    HFONT fontMono_ = nullptr;
    HBRUSH whiteBrush_ = nullptr;
    HBRUSH accentBrush_ = nullptr;
    HBRUSH dividerBrush_ = nullptr;
    HBRUSH borderBrush_ = nullptr;
    HBRUSH fieldBorderBrush_ = nullptr;
    HBRUSH inputDisabledBrush_ = nullptr;
    HBRUSH logBrush_ = nullptr;
    HBRUSH accentDisabledBrush_ = nullptr;
    HICON iconWindow_ = nullptr;
    HICON iconSmall_ = nullptr;
    HICON iconTray_ = nullptr;

    RECT clientArea_{};
    RECT logRect_{};
    RECT proxyAddressRect_{};
    RECT proxyPortRect_{};
    RECT preferenceEditRect_{};
    RECT tabDivider_{};

    COLORREF connectionColor_ = theme::kTextSecondary;
    COLORREF wifiStatusColor_ = theme::kTextSecondary;
    COLORREF proxyInfoColor_ = theme::kTextSecondary;
    COLORREF picoMessageColor_ = theme::kTextSecondary;
    std::wstring picoMessage_;

    NOTIFYICONDATAW tray_{};
    bool trayAdded_ = false;
    unsigned trayFailures_ = 0;

    std::shared_ptr<PicoSession> session_;
    std::wstring sessionPortName_;
    std::vector<SerialPortInfo> ports_;
    std::atomic<uint64_t> sessionGeneration_{0};
    std::unique_ptr<ProxyServer> proxy_;
    std::unique_ptr<BrowserWindow> browser_;
    std::unique_ptr<InfoWindow> about_, details_;
    std::unique_ptr<ConnectionsWindow> connections_;
    std::unique_ptr<DocumentWindow> documents_;
    std::vector<WifiNetwork> networks_;
    bool populatingNetworks_ = false;

    bool serialBusy_ = false;
    std::wstring serialBusyLabel_;
    bool scanning_ = false;
    bool wifiConnected_ = false;
    ULONGLONG lastStatusMs_ = 0, lastProbeMs_ = 0, wakeDeadline_ = 0;
    bool statusStale_ = false;
    std::optional<PicoStatus> renderedStatus_;
    bool wifiCommandBusy_ = false;
    bool proxyBusy_ = false;
    bool picoBusy_ = false;
    bool exiting_ = false;

    std::mutex resultMutex_;
    std::deque<WorkResult> results_;
    std::vector<Worker> workers_;
    std::mutex logMutex_;
    std::deque<std::wstring> pendingLogs_;
    std::mutex lostMutex_;
    LostEvent pendingLost_;
    bool hasPendingLost_ = false;
};

App::~App() {
    releaseResources();
}

void App::scaleFonts(int dpi) {
    if (dpi_ == dpi && fontBody_) return;
    dpi_ = dpi;
    scale_ = dpi / 96.0;
    HFONT old[] = {fontBody_, fontHeading_, fontSmall_, fontLabel_, fontMono_};
    fontBody_ = theme::createFont(static_cast<UINT>(dpi_), 100, FW_NORMAL);
    fontHeading_ = theme::createFont(static_cast<UINT>(dpi_), 100, FW_SEMIBOLD);
    fontSmall_ = theme::createFont(static_cast<UINT>(dpi_), 85, FW_NORMAL);
    fontLabel_ = theme::createFont(static_cast<UINT>(dpi_), 90, FW_SEMIBOLD);
    fontMono_ = theme::createFont(static_cast<UINT>(dpi_), 85, FW_NORMAL, L"Consolas");
    if (!old[0]) return;
    HFONT fonts[] = {fontBody_, fontHeading_, fontSmall_, fontLabel_, fontMono_};
    // Keep control state, selection and scroll positions when moving between monitors.
    for (HWND parent : {hwnd_, wifiDialog_}) {
        if (!parent) continue;
        for (HWND child = GetWindow(parent, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            auto current = reinterpret_cast<HFONT>(SendMessageW(child, WM_GETFONT, 0, 0));
            for (size_t i = 0; i < std::size(old); ++i) {
                if (current == old[i]) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(fonts[i]), FALSE);
            }
            wchar_t cls[32]{};
            GetClassNameW(child, cls, 32);
            if (!_wcsicmp(cls, L"ComboBox")) SendMessageW(child, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(22));
        }
    }
    RECT combo{};
    if (portCombo_ && GetWindowRect(portCombo_, &combo)) comboClosedHeight_ = combo.bottom - combo.top;
    if (networkView_) SendMessageW(ListView_GetHeader(networkView_), WM_SETFONT, reinterpret_cast<WPARAM>(fontLabel_), FALSE);
    for (HFONT font : old) DeleteObject(font);
}

void App::updateBrushes() {
    theme::replaceBrush(whiteBrush_, theme::kSurface);
    theme::replaceBrush(accentBrush_, theme::kAccent);
    theme::replaceBrush(dividerBrush_, theme::kDivider);
    theme::replaceBrush(borderBrush_, theme::kBorder);
    theme::replaceBrush(fieldBorderBrush_, theme::kInputBorder);
    theme::replaceBrush(inputDisabledBrush_, theme::kInputDisabled);
    theme::replaceBrush(logBrush_, theme::kLogBackground);
    theme::replaceBrush(accentDisabledBrush_, theme::kAccentDisabled);
}

void App::refreshTheme() {
    bool wasDark = theme::dark;
    bool error = picoMessageColor_ == theme::kError;
    bool success = picoMessageColor_ == theme::kSuccess;
    theme::apply(p::value[p::Theme]);
    if (wasDark == theme::dark) return;
    updateBrushes();
    picoMessageColor_ = error ? theme::kError : success ? theme::kSuccess : theme::kTextSecondary;
    for (HWND window : {hwnd_, wifiDialog_}) {
        if (!window) continue;
        theme::titleBar(window);
        for (HWND child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
            SetWindowTheme(child, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
    ListView_SetBkColor(networkView_, theme::kSurface);
    ListView_SetTextBkColor(networkView_, theme::kSurface);
    ListView_SetTextColor(networkView_, theme::kText);
    updateUiState();
    about_->refreshTheme();
    details_->refreshTheme();
    connections_->refreshTheme();
    browser_->refreshTheme();
    documents_->refreshTheme();
    for (HWND window : {hwnd_, wifiDialog_, popup_})
        if (window) RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void App::createResources() {
    scaleFonts(GetDpiForSystem());
    taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
    updateBrushes();

    auto loadIcon = [this](int width, int height) {
        return static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                             width, height, LR_DEFAULTCOLOR));
    };
    iconWindow_ = loadIcon(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    iconSmall_ = loadIcon(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
    iconTray_ = loadIcon(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
}

void App::releaseResources() {
    for (HFONT* font : {&fontBody_, &fontHeading_, &fontSmall_, &fontLabel_, &fontMono_}) {
        if (*font) DeleteObject(*font);
        *font = nullptr;
    }
    for (HBRUSH* brush : {&whiteBrush_, &accentBrush_, &dividerBrush_, &borderBrush_, &fieldBorderBrush_,
                          &inputDisabledBrush_, &logBrush_, &accentDisabledBrush_}) {
        if (*brush) DeleteObject(*brush);
        *brush = nullptr;
    }
    for (HICON* icon : {&iconWindow_, &iconSmall_, &iconTray_}) {
        if (*icon) DestroyIcon(*icon);
        *icon = nullptr;
    }
}

bool App::create(int showCommand) {
    p::init();
    theme::apply(p::value[p::Theme]);
    downTotal_ = _wcstoui64(p::read(L"Downloaded").c_str(), nullptr, 10);
    upTotal_ = _wcstoui64(p::read(L"Uploaded").c_str(), nullptr, 10);
    createResources();
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.style |= CS_DBLCLKS;
    wc.lpfnWndProc = &App::windowProc;
    wc.hInstance = instance_;
    wc.hIcon = iconWindow_ ? iconWindow_ : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = iconSmall_ ? iconSmall_ : wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) return false;

    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int available = static_cast<int>(work.bottom - work.top) - S(56);
    RECT rect{0, 0, S(510), std::clamp(available, S(kMinClientHeight), S(540))};
    AdjustWindowRectExForDpi(&rect, style, FALSE, 0, static_cast<UINT>(dpi_));
    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;
    int x = work.left + (work.right - work.left - width) / 2;
    int y = work.top + (work.bottom - work.top - height) / 2;
    if (p::value[p::Remember]) {
        width = std::min<int>(work.right - work.left, p::number(L"Width", width, width, 16000, L"Window"));
        height = std::min<int>(work.bottom - work.top, p::number(L"Height", height, S(kMinClientHeight), 16000, L"Window"));
        x = std::clamp<int>(p::number(L"Left", x, -32000, 32000, L"Window"), work.left, work.right - width);
        y = std::clamp<int>(p::number(L"Top", y, -32000, 32000, L"Window"), work.top, work.bottom - height);
    }
    hwnd_ = CreateWindowExW(p::value[p::Top] ? WS_EX_TOPMOST : 0, kWindowClass, L"PicoWisp", style, x, y, width, height, nullptr, nullptr,
                            instance_, this);
    if (!hwnd_) return false;
    theme::titleBar(hwnd_);

    browser_ = std::make_unique<BrowserWindow>(instance_, [this](const std::wstring& message) { queueLog(message); });
    about_ = std::make_unique<InfoWindow>(instance_);
    details_ = std::make_unique<InfoWindow>(instance_, true);
    connections_ = std::make_unique<ConnectionsWindow>(instance_);
    connections_->closeConnections = [this](std::vector<uint64_t> serials) {
        if (session_) launchWorker([session = session_, ids = std::move(serials)] {
            session->closeConnections(ids);
        });
    };
    documents_ = std::make_unique<DocumentWindow>(instance_);
    about_->openGitHub = [this] {
        ShellExecuteW(about_->window(), L"open", kProjectURL, nullptr, nullptr, SW_SHOWNORMAL);
    };
    about_->openNotices = [this] {
        if (documents_) documents_->openNotices(about_->window());
    };
    addTrayIcon();

    std::wstring proxyAddress;
    uint16_t proxyPort = kDefaultProxyPort;
    loadProxySettings(proxyAddress, proxyPort);
    if (p::read(L"Address", L"", L"Proxy").empty()) saveProxySettings(proxyAddress, proxyPort);
    SendMessageW(pref_[p::Lan], BM_SETCHECK, proxyAddress == L"0.0.0.0", 0);
    SetWindowTextW(proxyAddressEdit_, proxyAddress.c_str());
    SetWindowTextW(proxyPortEdit_, std::to_wstring(proxyPort).c_str());
    SendMessageW(autoStartCheck_, BM_SETCHECK, isAutoStartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    updateProxyInfo();
    refreshPorts();
    setPage(Page::Home);
    ShowWindow(hwnd_, p::value[p::Minimized] && trayAdded_ ? SW_HIDE : showCommand);
    UpdateWindow(hwnd_);
    if (p::failed) appendLog(L"Cannot write config.ini.");
    updateUiState();
    SetTimer(hwnd_, kStatsTimerId, p::interval(), nullptr);
    if (p::value[p::AutoUsb]) autoConnect();
    return true;
}

int App::run() {
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (about_ && about_->translate(message)) continue;
        if (details_ && details_->translate(message)) continue;
        if (connections_ && connections_->translate(message)) continue;
        if (wifiDialog_ && IsDialogMessageW(wifiDialog_, &message)) continue;
        if (message.message == WM_KEYDOWN && message.wParam == VK_TAB && IsChild(hwnd_, message.hwnd) &&
            IsDialogMessageW(hwnd_, &message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}

LRESULT CALLBACK App::windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    App* app = nullptr;
    if (message == WM_NCCREATE) {
        auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->hwnd_ = hwnd;
    } else {
        app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (app) return app->handleMessage(hwnd, message, wParam, lParam);
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void App::createControls() {
    auto make = [this](DWORD exStyle, const wchar_t* className, const wchar_t* text, DWORD style, int id,
                       HFONT font) {
        HWND control = CreateWindowExW(exStyle, className, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0,
                                       hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
        applyControlTheme(control, className, style);
        if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return control;
    };
    auto button = [&](const wchar_t* text, DWORD style, int id, HFONT font) {
        return make(0, L"BUTTON", text, style | BS_OWNERDRAW | WS_TABSTOP, id, font);
    };
    auto edit = [&](const wchar_t* text, DWORD style, int id, HFONT font, int limit, int margin) {
        HWND control = make(0, L"EDIT", text, style | ES_LEFT | WS_TABSTOP, id, font);
        if (control) {
            SendMessageW(control, EM_SETLIMITTEXT, static_cast<WPARAM>(limit), 0);
            SendMessageW(control, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(S(margin), S(margin)));
        }
        return control;
    };
    auto label = [&](const wchar_t* text, int id, HFONT font, DWORD extra = 0) {
        return make(0, L"STATIC", text, SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | extra, id, font);
    };

    tabHome_ = button(L"", 0, IDC_TAB_HOME, fontBody_);
    tabSettings_ = button(L"", 0, IDC_TAB_SETTINGS, fontBody_);


    serialLabel_ = label(L"USB", IDC_SERIAL_LABEL, fontHeading_);
    portCombo_ = make(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, IDC_PORT_COMBO, fontBody_);
    refreshButton_ = button(L"", 0, IDC_REFRESH, fontBody_);
    connectButton_ = button(tr(L"Connect", L"连接"), 0, IDC_CONNECT, fontBody_);
    menuButton_ = button(L"", 0, IDC_MENU, fontSmall_);
    connectionLabel_ = label(tr(L"Not connected", L"未连接"), IDC_CONNECTION_STATUS, fontSmall_, SS_RIGHT | SS_ENDELLIPSIS);

    wifiHeading_ = label(L"Wi-Fi", IDC_WIFI_HEADING, fontHeading_);
    wifiStatusLabel_ = label(tr(L"Not connected", L"未连接"), IDC_WIFI_STATUS, fontBody_, SS_ENDELLIPSIS);
    scanButton_ = button(tr(L"Scan", L"扫描"), 0, IDC_SCAN, fontBody_);
    wifiDisconnectButton_ = button(L"", 0, IDC_WIFI_DISCONNECT, fontBody_);
    networkView_ = make(0, WC_LISTVIEWW, L"",
                        LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER |
                            LVS_OWNERDRAWFIXED | WS_TABSTOP,
                        IDC_NETWORKS, fontBody_);
    if (networkView_) {
        networkBar_ = make(0, L"STATIC", L"", SS_NOTIFY, 0, fontBody_);
        SetWindowSubclass(networkBar_, scrollBarProc, IDC_NETWORKS, reinterpret_cast<DWORD_PTR>(networkView_));
        SetWindowSubclass(networkView_, networkListProc, 1, reinterpret_cast<DWORD_PTR>(networkBar_));
        ListView_SetExtendedListViewStyle(networkView_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        SetWindowTheme(networkView_, theme::dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        ListView_SetBkColor(networkView_, theme::kSurface);
        ListView_SetTextBkColor(networkView_, theme::kSurface);
        ListView_SetTextColor(networkView_, theme::kText);
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM | LVCF_FMT;
        column.fmt = LVCFMT_LEFT;
        column.pszText = const_cast<wchar_t*>(L"");
        column.cx = S(360);
        column.iSubItem = 0;
        ListView_InsertColumn(networkView_, 0, &column);
        column.pszText = const_cast<wchar_t*>(L"");
        column.cx = S(90);
        column.iSubItem = 1;
        ListView_InsertColumn(networkView_, 1, &column);
        column.pszText = const_cast<wchar_t*>(L"");
        column.cx = S(76);
        column.iSubItem = 2;
        ListView_InsertColumn(networkView_, 2, &column);
        HWND header = ListView_GetHeader(networkView_);
        if (header) SendMessageW(header, WM_SETFONT, reinterpret_cast<WPARAM>(fontLabel_), TRUE);
    }
    listenLabel_ = label(L"", IDC_LISTEN_LABEL, fontHeading_);
    portLabel_ = label(L"", IDC_PORT_LABEL, fontBody_);
    proxyAddressEdit_ = edit(L"", ES_AUTOHSCROLL, IDC_PROXY_ADDRESS, fontBody_, 15, 6);
    proxyPortEdit_ = edit(L"", ES_AUTOHSCROLL | ES_NUMBER, IDC_PROXY_PORT, fontBody_, 5, 6);
    proxyInfoLabel_ = label(L"", IDC_PROXY_STATUS, fontSmall_, SS_RIGHT | SS_ENDELLIPSIS);
    proxyStatsLabel_ = label(L"", IDC_PROXY_STATS, fontSmall_, SS_ENDELLIPSIS | SS_NOTIFY);
    trafficStatsLabel_ = label(L"", IDC_TRAFFIC_STATS, fontSmall_, SS_RIGHT | SS_ENDELLIPSIS | SS_NOTIFY);

    for (int i = 0; i < FieldCount; ++i) {
        int id = IDC_PICO_FIELD + i;
        if (settingCheckbox(i)) {
            inputs_[i] = make(0, L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, id, fontBody_);
            continue;
        }
        settingLabels_[i] = label(L"", IDC_PICO_LABEL + i, fontLabel_);
        if (settingEdit(i)) {
            bool ip = i >= Address && i <= Dns;
            bool hex = i == UsbVid || i == UsbPid;
            int limit = ip ? 15 : hex ? 4 : i == Manufacturer ? static_cast<int>(PW_USB_MANUFACTURER_UNITS) : 3;
            inputs_[i] = edit(L"", ES_AUTOHSCROLL | (ip || hex || i == Manufacturer ? 0 : ES_NUMBER), id, fontBody_, limit, 5);
            if (ip) SendMessageW(inputs_[i], EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(
                i == Address ? L"DHCP" : L"—"));
        } else {
            inputs_[i] = make(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, id, fontBody_);
            SendMessageW(inputs_[i], CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(22));
        }
    }
    for (int i = 1; i <= 20; ++i) {
        std::wstring value = std::to_wstring(i / 2) + (i % 2 ? L".5 s" : L" s");
        SendMessageW(inputs_[SignalTime], CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(value.c_str()));
    }
    backup_ = button(L"", 0, IDC_BACKUP, fontSmall_);
    restore_ = button(L"", 0, IDC_RESTORE, fontSmall_);
    picoSaveButton_ = button(L"", 0, IDC_PICO_SAVE, fontBody_);
    picoMessageLabel_ = label(L"", IDC_PICO_MESSAGE, fontSmall_, SS_ENDELLIPSIS);
    autoStartCheck_ = make(0, L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_AUTOSTART, fontBody_);
    group_ = make(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_TABSTOP, IDC_GROUP, fontHeading_);
    note_ = label(L"", 0, fontSmall_, SS_ENDELLIPSIS);
    clearHistory_ = button(L"", 0, IDC_CLEAR_HISTORY, fontSmall_);
    clearCache_ = button(L"", 0, IDC_CLEAR_CACHE, fontSmall_);
    action_ = button(L"", 0, IDC_ACTION, fontSmall_);
    reset_ = button(L"", 0, IDC_RESET, fontSmall_);
    for (int i = 0; i < p::Count; ++i) {
        const auto& o = p::options[i];
        if (!o.choices) {
            pref_[i] = make(0, L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_PREF + i, fontBody_);
            SendMessageW(pref_[i], BM_SETCHECK, p::value[i], 0);
        } else {
            prefLabel_[i] = label(L"", 0, fontSmall_);
            if (!*o.choices) {
                pref_[i] = edit(L"", ES_AUTOHSCROLL, IDC_PREF + i, fontBody_, i == p::Preferred ? 12 : 2048, 4);
                SetWindowTextW(pref_[i], (i == p::Preferred ? p::preferred : p::homepage).c_str());
            } else {
                pref_[i] = make(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_TABSTOP, IDC_PREF + i, fontBody_);
            }
        }
    }
    localizeControls();
    logEdit_ = make(0, L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, IDC_LOG, fontMono_);
    logBar_ = make(0, L"STATIC", L"", SS_NOTIFY, 0, fontBody_);
    SetWindowSubclass(logBar_, scrollBarProc, 1, reinterpret_cast<DWORD_PTR>(logEdit_));
    SetWindowSubclass(logEdit_, logEditProc, 1, reinterpret_cast<DWORD_PTR>(logBar_));
    SendMessageW(logEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    SendMessageW(logEdit_, EM_SETLIMITTEXT, 4194304, 0);

    SendMessageW(portCombo_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(22));
    RECT comboRect{};
    if (portCombo_ && GetWindowRect(portCombo_, &comboRect)) comboClosedHeight_ = comboRect.bottom - comboRect.top;
}

void App::localizeControls() {
    SetWindowTextW(tabHome_, tr(L"Home", L"首页"));
    SetWindowTextW(tabSettings_, tr(L"Settings", L"设置"));
    SetWindowTextW(refreshButton_, tr(L"Refresh", L"刷新"));
    SetWindowTextW(menuButton_, tr(L"Menu", L"菜单"));
    SetWindowTextW(wifiDisconnectButton_, tr(L"Disconnect", L"断开"));
    SetWindowTextW(listenLabel_, tr(L"Proxy",L"代理"));
    SetWindowTextW(portLabel_, tr(L"Port",L"端口"));
    SetWindowTextW(backup_, tr(L"Back up", L"备份"));
    SetWindowTextW(restore_, tr(L"Restore", L"恢复"));
    SetWindowTextW(picoSaveButton_, tr(L"Save to Pico", L"保存到 Pico"));
    SetWindowTextW(autoStartCheck_, tr(L"Start with Windows", L"开机启动"));
    SetWindowTextW(reset_, tr(L"Reset section", L"重置本组"));
    SetWindowTextW(clearHistory_, tr(L"Clear history", L"清除历史记录"));
    SetWindowTextW(clearCache_, tr(L"Clear cache", L"清除缓存"));
    const wchar_t* headers[] = {tr(L"Network", L"网络"), tr(L"Signal", L"信号"), tr(L"Security", L"安全性")};
    for (int i = 0; i < 3; ++i) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT;
        column.pszText = const_cast<wchar_t*>(headers[i]);
        ListView_SetColumn(networkView_, i, &column);
    }
    const wchar_t* names[FieldCount] = {
        tr(L"USB VID (hex)", L"USB VID（十六进制）"), tr(L"USB PID (hex)", L"USB PID（十六进制）"), tr(L"Manufacturer", L"厂商字符串"),
        tr(L"Tunnels (1–128)", L"隧道上限 (1–128)"), tr(L"Wi-Fi power", L"无线功耗"), tr(L"Status LED", L"状态指示灯"), tr(L"Wi-Fi region", L"无线区域"),
        tr(L"Join (10–60 s)", L"连接 (10–60 秒)"), tr(L"Retry (1–10 s)", L"重试 (1–10 秒)"), tr(L"TCP (5–60 s)", L"TCP (5–60 秒)"), tr(L"Signal refresh", L"信号刷新"),
        tr(L"IPv4 address", L"IPv4 地址"), tr(L"Subnet mask", L"子网掩码"), tr(L"Gateway", L"网关"), tr(L"DNS server", L"DNS 服务器"),
        tr(L"Join at startup", L"启动时连接"), tr(L"Reconnect", L"自动重连"), tr(L"Active slot", L"当前槽位"), tr(L"Erase this slot", L"清除此槽位")
    };
    for (int i = 0; i < FieldCount; ++i)
        SetWindowTextW(settingCheckbox(i) ? inputs_[i] : settingLabels_[i], names[i]);
    SendMessageW(inputs_[Dns], EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(tr(L"Automatic", L"自动")));
    auto options = [&](int field, std::initializer_list<const wchar_t*> items) {
        auto selected = SendMessageW(inputs_[field], CB_GETCURSEL, 0, 0);
        SendMessageW(inputs_[field], CB_RESETCONTENT, 0, 0);
        for (auto item : items) SendMessageW(inputs_[field], CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item));
        SendMessageW(inputs_[field], CB_SETCURSEL, selected, 0);
    };
    options(Power, {tr(L"Performance", L"性能优先"), tr(L"Off", L"关闭"), tr(L"Max savings", L"最大节能")});
    options(Led, {tr(L"Normal", L"常规"), tr(L"Errors only", L"仅错误"), tr(L"Off", L"关闭")});
    options(Region, {tr(L"China", L"中国"), tr(L"United States", L"美国"), tr(L"Japan", L"日本"), tr(L"United Kingdom", L"英国"), tr(L"Germany", L"德国"), tr(L"Canada", L"加拿大"), tr(L"Australia", L"澳大利亚"), tr(L"Worldwide", L"全球")});
    refreshProfiles(true);
    SendMessageW(group_, CB_RESETCONTENT, 0, 0);
    for (auto name : {tr(L"General",L"常规"),tr(L"Connection",L"连接"),
                      tr(L"Proxy",L"代理"),tr(L"Traffic",L"流量"),
                      tr(L"Browser",L"浏览器"),tr(L"Activity",L"日志"),L"Pico 2 W"})
        SendMessageW(group_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
    SendMessageW(group_, CB_SETCURSEL, groupIndex_, 0);
    SendMessageW(pref_[p::Preferred], EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(tr(L"Auto / COM10", L"自动 / COM10")));
    for (int i = 0; i < p::Count; ++i) {
        const auto& o = p::options[i];
        SetWindowTextW(o.choices ? prefLabel_[i] : pref_[i], tr(o.en, o.zh));
        if (!o.choices || !*o.choices) continue;
        SendMessageW(pref_[i], CB_RESETCONTENT, 0, 0);
        std::wstring list = o.choices;
        if (i == p::Theme) list = tr(L"System|Light|Dark", L"跟随系统|浅色|深色");
        if (i == p::Level) list = tr(L"Errors|Normal|Debug", L"错误|常规|调试");
        for (size_t pos = 0; pos != list.npos;) {
            size_t end = list.find(L'|', pos);
            auto item = list.substr(pos, end - pos);
            if (item == L"Auto") item = tr(L"Auto", L"自动");
            if (item == L"Off") item = tr(L"Off", L"关闭");
            SendMessageW(pref_[i], CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
            pos = end == list.npos ? end : end + 1;
        }
        SendMessageW(pref_[i], CB_SETCURSEL, p::value[i], 0);
    }
}

void App::refreshLanguage() {
    auto language = p::resolveLanguage(p::value[p::Language], GetUserDefaultUILanguage());
    if (language == p::language) return;
    p::language = language;
    localizeControls();
    if (ListView_GetItemCount(networkView_)) populateNetworks(true);
    updateUiState();
    layout();
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    about_->refreshLanguage();
    details_->refreshLanguage();
    updateDetails();
    connections_->refreshLanguage();
    browser_->refreshLanguage();
    documents_->refreshLanguage();
}

void App::updatePageVisibility() {
    bool home = page_ == Page::Home;
    ShowWindow(tabHome_, mini_ ? SW_HIDE : SW_SHOWNA);
    ShowWindow(menuButton_, mini_ ? SW_HIDE : SW_SHOWNA);
    ShowWindow(tabSettings_, mini_ ? SW_HIDE : SW_SHOWNA);
    ShowWindow(connectionLabel_, mini_ ? SW_HIDE : SW_SHOWNA);
    for (HWND control : {serialLabel_, portCombo_, refreshButton_, connectButton_, wifiHeading_, wifiStatusLabel_,
                         logEdit_, logBar_, scanButton_, wifiDisconnectButton_, proxyStatsLabel_, trafficStatsLabel_}) {
        ShowWindow(control, home && !mini_ ? SW_SHOWNA : SW_HIDE);
    }
    ShowWindow(proxyInfoLabel_, mini_ ? SW_HIDE : SW_SHOWNA);
    auto show = [&](HWND h, bool yes) { if (h) ShowWindow(h, !home && yes ? SW_SHOWNA : SW_HIDE); };
    bool device = groupIndex_ == p::Device;
    if (!home && device) refreshProfiles();
    show(group_, true);
    show(reset_, !device);
    show(note_, !device);
    show(action_, groupIndex_ == p::Browser || groupIndex_ == p::Activity);
    show(clearHistory_, groupIndex_ == p::Browser);
    show(clearCache_, groupIndex_ == p::Browser);
    show(autoStartCheck_, groupIndex_ == p::General);
    for (auto h : {portLabel_, proxyAddressEdit_, proxyPortEdit_}) show(h, groupIndex_ == p::Proxy);
    ShowWindow(listenLabel_, !mini_ && groupIndex_ == p::Proxy ? SW_SHOWNA : SW_HIDE);
    for (int i = 0; i < p::Count; ++i) {
        show(pref_[i], groupIndex_ == p::options[i].group);
        show(prefLabel_[i], groupIndex_ == p::options[i].group);
    }
    show(backup_, device);
    show(restore_, device);
    show(picoSaveButton_, device);
    show(picoMessageLabel_, device);
    for (int i = 0; i < FieldCount; ++i) {
        show(settingLabels_[i], device);
        show(inputs_[i], device);
    }
}

void App::toggleMini() {
    showMainWindow();
    if (!mini_) {
        if (!GetWindowPlacement(hwnd_, &fullPlacement_)) return;
        fullPage_ = page_;
        if (IsZoomed(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    }
    ShowWindow(hwnd_, SW_HIDE);
    mini_ = !mini_;
    auto style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
    style = mini_ ? (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP : (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW;
    // The shell registers taskbar buttons when a window becomes visible.
    SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
    auto ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, mini_ ? ex | WS_EX_TOOLWINDOW : ex & ~WS_EX_TOOLWINDOW);
    SetWindowPos(hwnd_, mini_ || p::value[p::Top] ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, S(miniWidth), S(miniHeight), SWP_NOMOVE | SWP_FRAMECHANGED | (mini_ ? 0 : SWP_NOSIZE));
    if (!mini_) SetWindowPlacement(hwnd_, &fullPlacement_);
    else ShowWindow(hwnd_, SW_SHOW);
    setPage(mini_ ? Page::Home : fullPage_);
    SetFocus(mini_ ? hwnd_ : menuButton_);
}

void App::setPage(Page page) {
    if (mini_ && page == Page::Settings) {
        fullPage_ = page;
        toggleMini();
        return;
    }
    page_ = page;
    layout();
    updatePageVisibility();
    for (HWND tab : {tabHome_, tabSettings_}) {
        if (tab) InvalidateRect(tab, nullptr, TRUE);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
    updateUiState();
}

void App::layout() {
    if (!hwnd_ || IsIconic(hwnd_)) return;
    GetClientRect(hwnd_, &clientArea_);
    int width = clientArea_.right;
    int height = clientArea_.bottom;
    int pad = S(10);
    int gap = S(6);
    int row = S(26);
    int tabHeight = S(32);
    bool sideLog = page_ == Page::Home && width >= S(880);
    int panel = sideLog ? std::clamp(width * 3 / 5, S(576), S(690)) : width;
    int right = panel - pad;
    if (mini_) {
        ShowWindow(networkBar_, SW_HIDE);
        ShowWindow(networkView_, SW_HIDE);
        tabDivider_ = {};
        trafficRect_ = RECT{1, 1, width - S(4), height - 1};
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    MoveWindow(tabHome_, S(2), 0, S(62), tabHeight, TRUE);
    MoveWindow(tabSettings_, S(64), 0, S(76), tabHeight, TRUE);
    int menuX = right - S(36);
    MoveWindow(menuButton_, menuX, S(3), S(36), tabHeight - S(6), TRUE);
    auto textWidth = [&](HWND control) {
        wchar_t text[96]{};
        int length = GetWindowTextW(control, text, static_cast<int>(std::size(text)));
        HDC dc = GetDC(hwnd_);
        HGDIOBJ old = SelectObject(dc, fontSmall_);
        SIZE size{};
        GetTextExtentPoint32W(dc, text, length, &size);
        SelectObject(dc, old);
        ReleaseDC(hwnd_, dc);
        return static_cast<int>(size.cx);
    };
    int headerRight = menuX - S(8);
    int proxyWidth = textWidth(proxyInfoLabel_);
    if (proxyWidth > 0) {
        proxyWidth += S(2);
        MoveWindow(proxyInfoLabel_, headerRight - proxyWidth, 0, proxyWidth, tabHeight, TRUE);
        headerRight -= proxyWidth + S(12);
    } else {
        MoveWindow(proxyInfoLabel_, menuX, 0, 0, tabHeight, TRUE);
    }
    MoveWindow(connectionLabel_, S(140), 0, std::max(0, headerRight - S(140)), tabHeight, TRUE);

    tabDivider_ = RECT{0, tabHeight, panel, tabHeight + 1};

    // Hide the log on Settings without disturbing its selection or scroll position.
    int y = tabHeight + S(8);
    int statsHeight = S(24);
    int homeBottom = y + 2 * row + 2 * gap + statsHeight;
    // The graph follows its setting, not whether scan results happen to be open.
    int trafficHeight = S(p::value[p::Graph] ? 74 : 28);
    int listSpace = height - homeBottom - gap - (sideLog ? S(8) : S(62)) - trafficHeight;
    int resultsHeight = S(26) + ListView_GetItemCount(networkView_) * S(kNetworkRowHeight);
    int listHeight = !ListView_GetItemCount(networkView_) ? 0 : std::min({listSpace, resultsHeight, S(26 + 6 * kNetworkRowHeight)});

    int logTop = homeBottom + (listHeight ? gap + listHeight : 0) + trafficHeight + pad;
    logTop = std::min(logTop, height - S(50));
    RECT log = sideLog ? RECT{panel, 0, width, height} : RECT{0, logTop, width, height};
    if (page_ == Page::Home && !EqualRect(&log, &logRect_)) {
        logRect_ = log;
        int first = static_cast<int>(SendMessageW(logEdit_, EM_GETFIRSTVISIBLELINE, 0, 0));
        auto scroll = logScroll(logEdit_);
        bool follow = p::value[p::Follow] && scroll.nPos + static_cast<int>(scroll.nPage) > scroll.nMax;
        int inset = sideLog ? tabHeight : S(22);
        MoveWindow(logBar_, log.right - pad - S(10), log.top + inset, S(10), log.bottom - log.top - inset - gap, TRUE);
        MoveWindow(logEdit_, log.left + pad, log.top + inset, log.right - log.left - 2 * pad - S(12),
                   log.bottom - log.top - inset - gap, TRUE);
        SendMessageW(logEdit_, EM_LINESCROLL, 0, (follow ? scroll.nMax : first) - SendMessageW(logEdit_, EM_GETFIRSTVISIBLELINE, 0, 0));
    }
    auto field = [&](HWND edit, RECT& bounds, int x, int w, int top) {
        bounds = RECT{x, top, x + w, top + row};
        MoveWindow(edit, x + 1, top + S(3), w - 2, row - S(6), TRUE);
    };
    bool showList = page_ == Page::Home && listHeight > 0;
    if (!showList) {
        ShowWindow(networkBar_, SW_HIDE);
        ShowWindow(networkView_, SW_HIDE);
    }
    if (page_ == Page::Home) {
        int x = pad + S(54);
        int actionX = right - S(110);
        int refreshX = actionX - gap - S(106);
        MoveWindow(serialLabel_, pad, y, x - pad, row, TRUE);
        MoveWindow(portCombo_, x, y + (row - comboClosedHeight_) / 2, refreshX - x - gap, S(240), TRUE);
        MoveWindow(refreshButton_, refreshX, y, S(106), row, TRUE);
        MoveWindow(connectButton_, actionX, y, right - actionX, row, TRUE);
        y += row + gap;
        MoveWindow(wifiHeading_, pad, y, x - pad, row, TRUE);
        MoveWindow(wifiStatusLabel_, x, y, refreshX - x - gap, row, TRUE);
        MoveWindow(scanButton_, refreshX, y, S(106), row, TRUE);
        MoveWindow(wifiDisconnectButton_, actionX, y, right - actionX, row, TRUE);
        y += row;
        if (showList) {
            y += gap;
            // Leave the proxy controls accessible during a scan.
            MoveWindow(networkView_, pad, y, right - pad, listHeight, TRUE);
            ShowWindow(networkView_, SW_SHOWNA);
            RECT rc{};
            GetClientRect(networkView_, &rc);
            ListView_SetColumnWidth(networkView_, 0, rc.right - S(110) - S(84));
            ListView_SetColumnWidth(networkView_, 1, S(110));
            ListView_SetColumnWidth(networkView_, 2, S(84));
            // Keep ListView keyboard navigation and wheel handling, but clip the native gutter.
            GetClientRect(networkView_, &rc);
            bool scroll = rc.right < right - pad && ListView_GetItemCount(networkView_) > ListView_GetCountPerPage(networkView_);
            HRGN clip = scroll ? CreateRectRgn(0, 0, rc.right, listHeight) : nullptr;
            if (!SetWindowRgn(networkView_, clip, TRUE) && clip) DeleteObject(clip);
            if (scroll) {
                RECT header{};
                GetWindowRect(ListView_GetHeader(networkView_), &header);
                int h = header.bottom - header.top;
                MoveWindow(networkBar_, pad + rc.right, y + h, right - pad - rc.right, listHeight - h, TRUE);
            }
            ShowWindow(networkBar_, scroll ? SW_SHOWNA : SW_HIDE);
            y += listHeight;
        }
        y += gap;
        int statsWidth = (right - pad + gap) / 2;
        MoveWindow(proxyStatsLabel_, pad, y + S(3), statsWidth, S(18), TRUE);
        MoveWindow(trafficStatsLabel_, pad + statsWidth, y + S(3), right - pad - statsWidth, S(18), TRUE);
        trafficRect_ = RECT{pad, y + statsHeight, right, (sideLog ? height : logTop) - pad};
    } else {
        MoveWindow(group_, pad, y, std::min(S(218), right - pad - S(170)), S(250), TRUE);
        MoveWindow(backup_, right - S(162), y, S(78), row, TRUE);
        MoveWindow(restore_, right - S(78), y, S(78), row, TRUE);
        MoveWindow(reset_, right - S(110), y, S(110), row, TRUE);
        if (groupIndex_ == p::Activity) MoveWindow(action_, right - S(257), y, S(141), row, TRUE);
        y += S(34);
        if (groupIndex_ != p::Device) {
            int index = 0;
            const int columns = width < S(710) ? 1 : 2;
            const int cell = (right - pad + gap) / columns;
            const int step = row + gap;
            const int labelWidth = S(108);
            if (groupIndex_ == p::Proxy) {
                int portX = columns == 1 ? right - S(140) : pad + cell;
                int portLabel = columns == 1 ? S(48) : labelWidth;
                MoveWindow(listenLabel_, pad, y, labelWidth, row, TRUE);
                field(proxyAddressEdit_, proxyAddressRect_, pad + labelWidth, portX - pad - labelWidth - gap, y);
                MoveWindow(portLabel_, portX, y, portLabel, row, TRUE);
                field(proxyPortEdit_, proxyPortRect_, portX + portLabel, right - portX - portLabel, y);
                index = columns;
            }
            for (int i = 0; i < p::Count; ++i) {
                const auto& option = p::options[i];
                if (groupIndex_ != option.group) continue;
                int x = pad + index % columns * cell, top = y + index / columns * step;
                int w = i == p::HomeUrl ? right - pad : cell - gap;
                if (prefLabel_[i]) {
                    MoveWindow(prefLabel_[i], x, top, labelWidth, row, TRUE);
                    x += labelWidth; w -= labelWidth;
                }
                if (!option.choices) MoveWindow(pref_[i], x, top, w, row, TRUE);
                else if (*option.choices) MoveWindow(pref_[i], x, top + (row - comboClosedHeight_) / 2, w, S(220), TRUE);
                else field(pref_[i], preferenceEditRect_, x, w, top);
                index += i == p::HomeUrl ? columns : 1;
            }
            if (groupIndex_ == p::General) {
                MoveWindow(autoStartCheck_, pad + index % columns * cell, y + index / columns * step, cell - gap, row, TRUE);
                ++index;
            }
            int noteY = y + (index + columns - 1) / columns * step;
            MoveWindow(note_, pad, noteY, right - pad, row, TRUE);
            if (groupIndex_ == p::Browser) {
                int stride = std::min(S(168), (right - pad + gap) / 3);
                int x = pad;
                for (HWND button : {clearHistory_, clearCache_, action_}) {
                    MoveWindow(button, x, noteY + step, stride - gap, row, TRUE);
                    x += stride;
                }
            }
            SetWindowTextW(action_, groupIndex_ == p::Browser ? tr(L"Clear all data",L"清除全部数据") : tr(L"Clear activity",L"清空日志"));
            SetWindowTextW(note_, groupIndex_ == p::Browser ? tr(L"Changes apply to the next browser window.",L"下次打开浏览器时生效。") :
                groupIndex_ == p::Proxy ? tr(L"Stop the proxy to edit. LAN access has no authentication.",L"停止代理后可编辑。局域网访问无身份验证。") :
                groupIndex_ == p::Activity ? tr(L"Disk logs may contain destination hosts.",L"磁盘日志可能包含访问的主机名。") : L"");
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        const bool wide = width >= S(710);
        const int columns = wide ? 4 : 2;
        const int stride = (right - pad + gap) / columns;
        const int totalRows = wide ? 6 : 10;
        const int rowsSpace = height - y - row - pad;
        const int step = wide ? std::clamp(rowsSpace / totalRows, S(46), S(54)) : std::clamp(rowsSpace / totalRows, row, S(34));
        int top = y;
        auto place = [&](int i, int x, int w, int lineTop) {
            int inputTop = lineTop;
            if (!wide) {
                if (settingLabels_[i]) {
                    int labelWidth = S(p::language != p::English ? 132 : 112);
                    MoveWindow(settingLabels_[i], x, lineTop, labelWidth, row, TRUE);
                    x += labelWidth;
                    w -= labelWidth;
                }
            } else if (settingLabels_[i]) {
                MoveWindow(settingLabels_[i], x, lineTop, w, S(17), TRUE);
                inputTop += S(18);
            }
            if (settingEdit(i)) field(inputs_[i], inputRects_[i], x, w, inputTop);
            else if (settingCheckbox(i)) MoveWindow(inputs_[i], x, inputTop, w, row, TRUE);
            else MoveWindow(inputs_[i], x, inputTop + (row - comboClosedHeight_) / 2, w, S(220), TRUE);
        };

        place(UsbVid, pad, stride - gap, top);
        place(UsbPid, pad + stride, stride - gap, top);
        if (wide) place(Manufacturer, pad + 2 * stride, right - pad - 2 * stride, top);
        else place(Manufacturer, pad, right - pad, top + step);
        top += (wide ? 1 : 2) * step;

        place(Profile, pad, stride - gap, top);
        place(Forget, pad + stride, stride - gap, top);
        top += step;

        const int globalFields[] = {Tunnels, Power, Led, Region, JoinTime, RetryTime, TcpTime, SignalTime,
                                    Address, Mask, Gateway, Dns, AutoJoin, Reconnect};
        for (int i = 0; i < static_cast<int>(std::size(globalFields)); ++i) {
            int x = pad + (i % columns) * stride;
            place(globalFields[i], x, stride - gap, top + (i / columns) * step);
        }
        top += (wide ? 4 : 7) * step;
        MoveWindow(picoMessageLabel_, pad, top, right - pad - S(120), row, TRUE);
        MoveWindow(picoSaveButton_, right - S(114), top, S(114), row, TRUE);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::paint() {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd_, &ps);
    FillRect(dc, &clientArea_, whiteBrush_);
    if (mini_) FrameRect(dc, &clientArea_, fieldBorderBrush_);
    else FillRect(dc, &tabDivider_, dividerBrush_);
    auto field = [&](const RECT& rect, HWND edit) {
        bool enabled = IsWindowEnabled(edit) != FALSE;
        bool focused = enabled && GetFocus() == edit;
        FillRect(dc, &rect, enabled ? whiteBrush_ : inputDisabledBrush_);
        FrameRect(dc, &rect, focused ? accentBrush_ : enabled ? fieldBorderBrush_ : borderBrush_);
    };
    if (page_ == Page::Home) {
        drawTraffic(dc);
    } else if (groupIndex_ == p::Proxy) {
        field(proxyAddressRect_, proxyAddressEdit_);
        field(proxyPortRect_, proxyPortEdit_);
    } else if (groupIndex_ == p::Connection || groupIndex_ == p::Browser) {
        field(preferenceEditRect_, pref_[groupIndex_ == p::Connection ? p::Preferred : p::HomeUrl]);
    } else if (groupIndex_ == p::Device) {
        for (int i = 0; i < FieldCount; ++i) {
            if (settingEdit(i)) field(inputRects_[i], inputs_[i]);
        }
    }
    if (mini_ || page_ != Page::Home) {
        EndPaint(hwnd_, &ps);
        return;
    }
    RECT logArea = logRect_;
    FillRect(dc, &logArea, logBrush_);
    RECT line = logArea;
    if (logArea.left) line.right = line.left + 1;
    else line.bottom = line.top + 1;
    FillRect(dc, &line, dividerBrush_);
    RECT caption{logArea.left + S(10), logArea.top, logArea.right, logArea.top + (logArea.left ? S(32) : S(22))};
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, theme::kTextSecondary);
    HGDIOBJ oldFont = SelectObject(dc, fontLabel_);
    DrawTextW(dc, tr(L"Activity", L"活动日志"), -1, &caption, DT_SINGLELINE | DT_VCENTER);
    SelectObject(dc, oldFont);
    EndPaint(hwnd_, &ps);
}

int App::prompt(HWND owner, const wchar_t* text, const wchar_t* title, UINT flags) {
    struct Prompt { App* app; const wchar_t* text; const wchar_t* title; bool confirm; } data{this, text, title, (flags & MB_TYPEMASK) == MB_YESNO};
    struct { DLGTEMPLATE dialog; WORD menu, cls, caption; } layout{};
    layout.dialog.style = WS_POPUP | WS_CLIPCHILDREN | DS_MODALFRAME;
    auto proc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR {
        if (msg == WM_INITDIALOG) SetWindowLongPtrW(h, DWLP_USER, lp);
        auto* p = reinterpret_cast<Prompt*>(GetWindowLongPtrW(h, DWLP_USER));
        if (!p) return FALSE;
        App& app = *p->app;
        auto S = [&](int n) { return app.S(n); };
        switch (msg) {
            case WM_INITDIALOG: {
                SetWindowTextW(h, p->title);
                RECT r{0, 0, S(328), 0};
                HDC dc = GetDC(h);
                auto old = SelectObject(dc, app.fontBody_);
                DrawTextW(dc, p->text, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                SelectObject(dc, old);
                ReleaseDC(h, dc);
                int width = S(360), height = S(106) + r.bottom;
                POINT pos = popupPosition(GetWindow(h, GW_OWNER), width, height);
                SetWindowPos(h, nullptr, pos.x, pos.y, width, height, SWP_NOZORDER);
                addDismiss(h, app.instance_, app.dpi_);
                auto button = [&](int id, const wchar_t* label, int inset) {
                    return CreateWindowExW(0, L"BUTTON", label, WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
                        width - S(inset), height - S(44), S(88), S(28), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), app.instance_, nullptr);
                };
                HWND ok = button(IDOK, tr(L"OK", L"确定"), 104);
                HWND cancel = p->confirm ? button(IDCANCEL, tr(L"Cancel", L"取消"), 200) : ok;
                SendMessageW(h, DM_SETDEFID, p->confirm ? IDCANCEL : IDOK, 0);
                SetFocus(cancel);
                return FALSE;
            }
            case WM_COMMAND:
                if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL || LOWORD(wp) == kDismiss) {
                    EndDialog(h, LOWORD(wp) == IDOK ? (p->confirm ? IDYES : IDOK) : IDCANCEL);
                    return TRUE;
                }
                break;
            case WM_CLOSE: EndDialog(h, IDCANCEL); return TRUE;
            case WM_ERASEBKGND: return TRUE;
            case WM_DRAWITEM: {
                auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
                if (item.CtlID == kDismiss) drawDismiss(item, app.dpi_);
                else app.drawButton(item);
                return TRUE;
            }
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC dc = BeginPaint(h, &ps);
                RECT r{}; GetClientRect(h, &r);
                FillRect(dc, &r, app.whiteBrush_);
                drawCaption(h, dc, app.fontHeading_, app.dpi_);
                r.left = S(16); r.right -= S(16); r.top = S(40);
                auto old = SelectObject(dc, app.fontBody_);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, theme::kText);
                DrawTextW(dc, p->text, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
                SelectObject(dc, old);
                EndPaint(h, &ps);
                return TRUE;
            }
        }
        return FALSE;
    };
    return static_cast<int>(DialogBoxIndirectParamW(instance_, &layout.dialog, owner, proc, reinterpret_cast<LPARAM>(&data)));
}

void App::drawButton(const DRAWITEMSTRUCT& item) {
    int id = static_cast<int>(item.CtlID);
    bool disabled = (item.itemState & ODS_DISABLED) != 0;
    bool pressed = (item.itemState & ODS_SELECTED) != 0;
    bool hot = (item.itemState & ODS_HOTLIGHT) != 0 && !disabled;
    if (id == IDC_MENU) {
        FillRect(item.hDC, &item.rcItem, whiteBrush_);
        if (pressed || hot) {
            COLORREF background = pressed ? theme::kSecondaryPressed : theme::kSecondaryHover;
            theme::roundedBox(item.hDC, item.rcItem, S(8), background, background);
        }
        HBRUSH ink = CreateSolidBrush(disabled ? theme::kTextDisabled : theme::kText);
        int centerX = (item.rcItem.left + item.rcItem.right) / 2;
        int centerY = (item.rcItem.top + item.rcItem.bottom) / 2;
        int thickness = std::max(1, S(2));
        for (int i = -1; i <= 1; ++i) {
            int top = centerY + i * S(6) - thickness / 2;
            RECT bar{centerX - S(9), top, centerX + S(9), top + thickness};
            FillRect(item.hDC, &bar, ink);
        }
        DeleteObject(ink);
        if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0) {
            RECT focus = item.rcItem;
            InflateRect(&focus, -S(3), -S(3));
            DrawFocusRect(item.hDC, &focus);
        }
        return;
    }
    int next = session_ && session_->isOpen() && !wifiConnected_ ? IDC_SCAN : IDC_CONNECT;
    bool primary = id == next || id == IDC_PICO_SAVE || id == IDOK;
    COLORREF background = theme::kSurface;
    COLORREF foreground = theme::kText;
    COLORREF border = theme::kSecondaryBorder;

    if (isTabButton(id)) {
        bool active = id == (page_ == Page::Home ? IDC_TAB_HOME : IDC_TAB_SETTINGS);
        if (active) {
            foreground = theme::kAccent;
        } else {
            foreground = theme::kTextSecondary;
            background = pressed ? theme::kSecondaryPressed : hot ? theme::kSecondaryHover : theme::kSurface;
        }
        HBRUSH brush = CreateSolidBrush(background);
        FillRect(item.hDC, &item.rcItem, brush);
        DeleteObject(brush);
        if (active) {
            RECT marker = item.rcItem;
            marker.top = marker.bottom - S(2);
            InflateRect(&marker, -S(8), 0);
            FillRect(item.hDC, &marker, accentBrush_);
        }
    } else {
        if (primary) {
            background = disabled ? theme::kAccentDisabled : pressed ? theme::kAccentPressed : hot ? theme::kAccentHover : theme::kAccent;
            foreground = disabled ? theme::kAccentDisabledText : theme::kSurface;
            border = background;
        } else if (disabled) {
            background = theme::kSecondaryDisabled;
            foreground = theme::kTextDisabled;
            border = theme::kBorder;
        } else if (pressed) {
            background = theme::kSecondaryPressed;
        } else if (hot) {
            background = theme::kSecondaryHover;
        }
        FillRect(item.hDC, &item.rcItem, whiteBrush_);
        theme::roundedBox(item.hDC, item.rcItem, S(8), background, border);
    }
    wchar_t text[96]{};
    GetWindowTextW(item.hwndItem, text, static_cast<int>(std::size(text)));
    int oldMode = SetBkMode(item.hDC, TRANSPARENT);
    COLORREF oldColor = SetTextColor(item.hDC, foreground);
    HFONT oldFont = static_cast<HFONT>(SelectObject(item.hDC, primary || foreground == theme::kAccent ? fontHeading_ : fontBody_));
    RECT textRect = item.rcItem;
    DrawTextW(item.hDC, text, -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(item.hDC, oldFont);
    SetTextColor(item.hDC, oldColor);
    SetBkMode(item.hDC, oldMode);
    if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0) {
        RECT focus = item.rcItem;
        InflateRect(&focus, -S(3), -S(3));
        DrawFocusRect(item.hDC, &focus);
    }
}

void App::drawNetworkItem(const DRAWITEMSTRUCT& item) {
    int index = static_cast<int>(item.itemID);
    if (index < 0 || static_cast<size_t>(index) > networks_.size()) return;

    bool selected = (item.itemState & ODS_SELECTED) != 0;
    bool enabled = IsWindowEnabled(networkView_) != FALSE;
    COLORREF background = selected ? theme::kSecondaryHover : theme::kSurface;
    HBRUSH brush = CreateSolidBrush(background);
    FillRect(item.hDC, &item.rcItem, brush);
    DeleteObject(brush);
    if (selected) {
        RECT marker{item.rcItem.left, item.rcItem.top, item.rcItem.left + S(3), item.rcItem.bottom};
        FillRect(item.hDC, &marker, accentBrush_);
    }
    if (static_cast<size_t>(index) == networks_.size()) {
        int saved = SaveDC(item.hDC);
        SelectObject(item.hDC, fontBody_);
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, enabled ? theme::kAccent : theme::kTextDisabled);
        RECT r = item.rcItem;
        r.left += S(6);
        DrawTextW(item.hDC, tr(L"＋  Other network…", L"＋  其他网络…"), -1, &r, DT_SINGLELINE | DT_VCENTER);
        RestoreDC(item.hDC, saved);
        return;
    }
    const auto& network = networks_[index];
    int col0 = ListView_GetColumnWidth(networkView_, 0);
    int col1 = ListView_GetColumnWidth(networkView_, 1);
    int oldMode = SetBkMode(item.hDC, TRANSPARENT);
    HFONT oldFont = static_cast<HFONT>(SelectObject(item.hDC, fontBody_));
    std::wstring name = displaySsid(network.ssid);
    SetTextColor(item.hDC, enabled ? theme::kText : theme::kTextDisabled);
    RECT nameRect{item.rcItem.left + S(6), item.rcItem.top, item.rcItem.left + col0 - S(8), item.rcItem.bottom};
    DrawTextW(item.hDC, name.c_str(), -1, &nameRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    std::wstring signal = std::to_wstring(network.rssi) + L" dBm";
    COLORREF signalColor = network.rssi >= -60 ? theme::kSuccess : network.rssi >= -75 ? theme::kWarning : theme::kError;
    if (!enabled) signalColor = theme::kTextDisabled;
    SetTextColor(item.hDC, signalColor);
    RECT signalRect{item.rcItem.left + col0, item.rcItem.top, item.rcItem.left + col0 + col1, item.rcItem.bottom};
    int bars = network.rssi >= -60 ? 4 : network.rssi >= -70 ? 3 : network.rssi >= -80 ? 2 : 1;
    for (int i = 0; i < 4; ++i) {
        int x = signalRect.left + S(5 * i);
        int bottom = (signalRect.top + signalRect.bottom) / 2 + S(7);
        RECT bar{x, bottom - S(5 + 3 * i), x + S(3), bottom};
        FillRect(item.hDC, &bar, i < bars && enabled ? accentBrush_ : borderBrush_);
    }
    signalRect.left += S(26);
    DrawTextW(item.hDC, signal.c_str(), -1, &signalRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SetTextColor(item.hDC, enabled ? theme::kTextSecondary : theme::kTextDisabled);
    std::wstring security = networkSecurity(network);
    if (network.saved && enabled) SetTextColor(item.hDC, theme::kSuccess);
    RECT securityRect{item.rcItem.left + col0 + col1, item.rcItem.top, item.rcItem.right - S(6), item.rcItem.bottom};
    DrawTextW(item.hDC, security.c_str(), -1, &securityRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(item.hDC, oldFont);
    SetBkMode(item.hDC, oldMode);
}

HBRUSH App::colorControl(HDC dc, HWND control) {
    int id = GetDlgCtrlID(control);
    if (id == IDC_LOG) {
        SetBkColor(dc, theme::kLogBackground);
        SetTextColor(dc, theme::kText);
        return logBrush_;
    }
    if (isInputControl(id)) {
        bool enabled = IsWindowEnabled(control) != FALSE;
        SetBkColor(dc, enabled ? theme::kSurface : theme::kInputDisabled);
        SetTextColor(dc, enabled ? theme::kText : theme::kTextDisabled);
        return enabled ? whiteBrush_ : inputDisabledBrush_;
    }
    COLORREF color = id >= IDC_PICO_LABEL && id < IDC_PICO_LABEL + static_cast<int>(FieldCount) ? theme::kTextSecondary : theme::kText;
    switch (id) {
        case IDC_PORT_LABEL:

            color = theme::kTextSecondary;
            break;
        case IDC_CONNECTION_STATUS:
            color = connectionColor_;
            break;
        case IDC_WIFI_STATUS:
            color = wifiStatusColor_;
            break;
        case IDC_PROXY_STATUS:
            color = proxyInfoColor_;
            break;
        case IDC_PROXY_STATS:
        case IDC_TRAFFIC_STATS:
            color = theme::kAccent;
            break;
        case IDC_PICO_MESSAGE:
            color = picoMessageColor_;
            break;
        default:
            break;
    }
    SetBkColor(dc, theme::kSurface);
    SetTextColor(dc, color);
    return whiteBrush_;
}

std::wstring App::selectedPort() const {
    int index = static_cast<int>(SendMessageW(portCombo_, CB_GETCURSEL, 0, 0));
    if (index == CB_ERR || static_cast<size_t>(index) >= ports_.size()) return {};
    return ports_[static_cast<size_t>(index)].port;
}

void App::autoConnect() {
    if (session_ || serialBusy_ || exiting_ || manualOff_ || wifiDialog_) return;
    for (size_t i = 0; i < ports_.size(); ++i) {
        const auto& port = ports_[i];
        if (!port.isPicoWisp || (!p::preferred.empty() && _wcsicmp(port.port.c_str(), p::preferred.c_str()))) continue;
        SendMessageW(portCombo_, CB_SETCURSEL, i, 0);
        usbLost_ = true;
        connectClicked();
        return;
    }
}

void App::saveEndpoint() {
    if (proxy_ || proxyBusy_) return;
    auto address = trimText(controlText(proxyAddressEdit_));
    uint16_t port = 0;
    if (!isIPv4Address(address) || !parsePortText(controlText(proxyPortEdit_), port)) {
        SetWindowTextW(note_, tr(L"Invalid IPv4 address or port (1–65535). Not saved.",L"地址或端口无效，未保存。"));
        return;
    }
    SendMessageW(pref_[p::Lan], BM_SETCHECK, address == L"0.0.0.0", 0);
    if (saveProxySettings(address, port)) appendLog(L"Cannot write config.ini.");
    else SetWindowTextW(note_, tr(L"Saved. LAN access has no authentication.",L"已保存。局域网访问无身份验证。"));
}

void App::changePref(int i) {
    const auto& o = p::options[i];
    if (i == p::Lan) {
        bool all = SendMessageW(pref_[i], BM_GETCHECK, 0, 0) == BST_CHECKED;
        if (all && prompt(hwnd_, tr(L"Allow unauthenticated access on every network interface?", L"允许所有网卡接受未经身份验证的代理连接？"),
                              L"PicoWisp", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            SendMessageW(pref_[i], BM_SETCHECK, BST_UNCHECKED, 0);
            return;
        }
        SetWindowTextW(proxyAddressEdit_, all ? L"0.0.0.0" : kDefaultProxyAddress);
        saveEndpoint();
        return;
    }
    if (i == p::HomeUrl || i == p::Preferred) {
        auto text = trimText(controlText(pref_[i]));
        auto& target = i == p::HomeUrl ? p::homepage : p::preferred;
        if (i == p::HomeUrl && text.empty()) text = p::kBlankPage;
        if (i == p::HomeUrl ? !p::validUrl(text) : !text.empty() && (text.size() < 4 || _wcsnicmp(text.c_str(), L"COM", 3) || text.find_first_not_of(L"0123456789", 3) != text.npos)) {
            SetWindowTextW(pref_[i], target.c_str());
            SetWindowTextW(note_, tr(L"Invalid value. Previous setting restored.",L"输入无效，已恢复原值。"));
            return;
        }
        target = text;
        p::write(o.key, text);
    } else {
        int n = static_cast<int>(SendMessageW(pref_[i], o.choices ? CB_GETCURSEL : BM_GETCHECK, 0, 0));
        if (n < 0) return;
        p::value[i] = n;
        p::write(o.key, std::to_wstring(n));
        if (i == p::Language) refreshLanguage();
        if (i == p::Theme) refreshTheme();
        if (i == p::Top) SetWindowPos(hwnd_, n ? HWND_TOPMOST : HWND_NOTOPMOST, 0,0,0,0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (i == p::Interval || i == p::Duration) {
            traffic_.clear();
            SetTimer(hwnd_, kStatsTimerId, p::interval(), nullptr);
        }
        if (i == p::AutoProxy) { attempted_ = false; if (n) proxyOff_ = false; }
        if (i == p::Restore && !n) resumeProxy_ = false;
        if (i == p::Retry || i == p::RetryUsb) {
            KillTimer(hwnd_, kReconnectTimerId);
            if (p::value[p::RetryUsb] && !session_ && !manualOff_) SetTimer(hwnd_, kReconnectTimerId, 500, nullptr);
        }
        if (i == p::Graph) layout();
        if (i == p::Private) EnableWindow(pref_[p::ClearExit], !n);
        updateTrayIcon();
    }
    if (p::failed) SetWindowTextW(note_, tr(L"Cannot write config.ini.",L"无法写入 config.ini。"));
}

void App::refreshPorts() {
    if (!portCombo_ || session_ || serialBusy_) return;
    if (p::value[p::RetryUsb] && usbLost_ && !manualOff_ && !exiting_) {
        constexpr int delay[] = {1,3,5,10,30};
        SetTimer(hwnd_, kReconnectTimerId, delay[p::value[p::Retry]] * 1000, nullptr);
    }
    std::wstring previous = selectedPort();
    ports_ = listSerialPorts();
    SendMessageW(portCombo_, CB_RESETCONTENT, 0, 0);
    for (const SerialPortInfo& port : ports_) {
        std::wstring label = port.name.empty() ? port.port : port.name + L" (" + port.port + L")";
        SendMessageW(portCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    int selected = -1;
    for (size_t i = 0; i < ports_.size(); ++i) {
        if (ports_[i].isPicoWisp) {
            selected = static_cast<int>(i);
            break;
        }
    }
    if (selected < 0) {
        for (size_t i = 0; i < ports_.size(); ++i) {
            if (ports_[i].port == previous) {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (selected < 0 && !ports_.empty()) selected = 0;
    SendMessageW(portCombo_, CB_SETCURSEL, static_cast<WPARAM>(selected), 0);
    updateUiState();
}

std::wstring speedText(uint64_t bytes) {
    wchar_t buf[48];
    switch (p::value[p::Unit]) {
        case 1: swprintf_s(buf, L"%.1f KB/s", bytes / 1024.0); break;
        case 2: swprintf_s(buf, L"%.2f MB/s", bytes / 1048576.0); break;
        case 3: swprintf_s(buf, L"%.2f Mbps", bytes * 8.0 / 1e6); break;
        case 4: return std::to_wstring(bytes) + L" B/s";
        default: return formatBytes(bytes) + L"/s";
    }
    return buf;
}

void App::saveTotals() {
    p::write(L"Downloaded", std::to_wstring(downTotal_));
    p::write(L"Uploaded", std::to_wstring(upTotal_));
}

void App::updateProxyStats() {
    if (!proxyStatsLabel_) return;
    ULONGLONG now = GetTickCount64();
    auto stats = retired_;
    for (auto server : {proxy_.get(), browserProxy_.get()}) {
        if (!server) continue;
        auto current = server->stats();
        stats.requests += current.requests;
        stats.activeClients += current.activeClients;
        stats.bytesUp += current.bytesUp;
        stats.bytesDown += current.bytesDown;
    }
    if (lastSample_) {
        ULONGLONG elapsed = now - lastSample_;
        if (elapsed + 20 < static_cast<unsigned>(p::interval())) return;
        traffic_.push_back({(stats.bytesDown - lastStats_.bytesDown) * 1000 / elapsed,
                            (stats.bytesUp - lastStats_.bytesUp) * 1000 / elapsed});
        while (static_cast<int>(traffic_.size()) > p::samples()) traffic_.pop_front();
    }
    downTotal_ += stats.bytesDown - lastStats_.bytesDown;
    upTotal_ += stats.bytesUp - lastStats_.bytesUp;
    lastStats_ = stats;
    if (p::value[p::TraySpeed]) updateTrayIcon();
    lastSample_ = now;
    SetWindowTextW(proxyStatsLabel_, (std::to_wstring(stats.requests) + tr(L" requests   ·   ", L" 个请求   ·   ") +
        std::to_wstring(stats.activeClients) + tr(L" active", L" 个活动连接")).c_str());
    SetWindowTextW(trafficStatsLabel_, (L"↓ " + formatBytes(stats.bytesDown) + L"    ↑ " + formatBytes(stats.bytesUp)).c_str());
    if (page_ == Page::Home) InvalidateRect(hwnd_, &trafficRect_, FALSE);
}

void App::drawTraffic(HDC dc) {
    const RECT& box = trafficRect_;
    if (box.bottom - box.top < S(22) || !RectVisible(dc, &box)) return;
    Rates rates = traffic_.empty() ? Rates{} : traffic_.back();
    int saved = SaveDC(dc);
    SetBkMode(dc, TRANSPARENT);
    if (mini_) {
        SelectObject(dc, fontLabel_);
        int mid = (box.top + box.bottom) / 2;
        RECT divider{box.right - S(35), box.top + S(6), box.right - S(35) + 1, box.bottom - S(6)};
        FillRect(dc, &divider, dividerBrush_);
        RECT count{divider.right, box.top, box.right, mid};
        SetTextColor(dc, theme::kTextSecondary);
        SelectObject(dc, fontSmall_);
        DrawTextW(dc, tr(L"Live", L"活跃"), -1, &count, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        count.top = mid; count.bottom = box.bottom;
        SelectObject(dc, fontLabel_);
        SetTextColor(dc, theme::kText);
        DrawTextW(dc, std::to_wstring(lastStats_.activeClients).c_str(), -1, &count, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        for (int i = 0; i < 2; ++i) {
            RECT row{S(8), i ? mid : box.top, box.right - S(42), i ? box.bottom : mid};
            SetTextColor(dc, i ? theme::kSuccess : theme::kAccent);
            DrawTextW(dc, i ? L"↑" : L"↓", -1, &row, DT_SINGLELINE | DT_VCENTER);
            row.left += S(15);
            SetTextColor(dc, theme::kText);
            auto rate = speedText((proxy_ || browserProxy_) ? (i ? rates.up : rates.down) : 0);
            DrawTextW(dc, rate.c_str(), -1, &row, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        }
        RestoreDC(dc, saved);
        return;
    }
    uint64_t peak = 1;
    for (auto r : traffic_) peak = std::max({peak, r.down, r.up});
    int stride = (box.right - box.left + S(16)) / 2;
    for (int i = 0; i < 2; ++i) {
        int x = box.left + i * stride;
        int w = stride - S(16);
        int top = box.top + S(22);
        int bottom = std::min<int>(box.bottom - S(3), top + S(46));
        COLORREF color = i ? theme::kSuccess : theme::kAccent;
        RECT title{x, box.top, x + w, top};
        SelectObject(dc, fontBody_);
        SetTextColor(dc, theme::kTextSecondary);
        DrawTextW(dc, i ? tr(L"Upload",L"上传") : tr(L"Download",L"下载"), -1, &title, DT_SINGLELINE | DT_VCENTER);
        SelectObject(dc, fontHeading_);
        SetTextColor(dc, (proxy_ || browserProxy_) ? color : theme::kTextDisabled);
        std::wstring rate = (proxy_ || browserProxy_) ? speedText(i ? rates.up : rates.down) : L"—";
        DrawTextW(dc, rate.c_str(), -1, &title, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
        if (!p::value[p::Graph] || bottom - top < S(12)) continue;
        for (int j = 0; j <= 2; ++j) {
            int y = top + (bottom - top) * j / 2;
            RECT grid{x, y, x + w, y + 1};
            FillRect(dc, &grid, dividerBrush_);
        }
        // Horizontal tangents keep every segment inside its two measured values.
        HPEN pen = CreatePen(PS_SOLID, std::max(1, S(2)), color);
        auto old = SelectObject(dc, pen);
        int index = p::samples() - static_cast<int>(traffic_.size());
        POINT last{};
        bool first = true;
        for (auto r : traffic_) {
            auto value = i ? r.up : r.down;
            POINT pt{x + index++ * (w - 1) / (p::samples() - 1), bottom - static_cast<int>(value * (bottom - top) / peak)};
            if (first) MoveToEx(dc, pt.x, pt.y, nullptr);
            else {
                LONG mid = (last.x + pt.x) / 2;
                POINT curve[] = {{mid,last.y},{mid,pt.y},pt};
                PolyBezierTo(dc, curve, 3);
            }
            first = false;
            last = pt;
        }
        SelectObject(dc, old);
        DeleteObject(pen);
    }
    RestoreDC(dc, saved);
}

void App::updateDetails() {
    details_->update(session_, controlText(proxyAddressEdit_) + L":" + controlText(proxyPortEdit_),
                     proxy_ != nullptr, browserProxy_ != nullptr, lastStats_, downTotal_, upTotal_);
}

void App::updateConnections() {
    if (connections_) connections_->update(session_);
}

void App::updateProxyInfo() {
    if (!proxyInfoLabel_) return;
    std::wstring info;
    if (proxy_) {
        info = proxyBusy_ ? tr(L"Proxy stopping...", L"正在停止代理…") : tr(L"●  Proxy running", L"●  代理运行中");
        proxyInfoColor_ = proxyBusy_ ? theme::kWarning : theme::kSuccess;
    } else {
        info.clear();
        proxyInfoColor_ = theme::kTextSecondary;
    }
    wchar_t current[96]{};
    int length = GetWindowTextW(proxyInfoLabel_, current, static_cast<int>(std::size(current)));
    bool changed = info != std::wstring(current, static_cast<size_t>(length));
    SetWindowTextW(proxyInfoLabel_, info.c_str());
    if (changed && hwnd_) layout();
    updateProxyStats();
    InvalidateRect(proxyInfoLabel_, nullptr, TRUE);
}

void App::refreshProfiles(bool force) {
    auto names = session_ ? session_->deviceInfo().profiles : std::vector<std::string>{};
    HWND box = inputs_[Profile];
    if ((!force && names == profiles_) || dropOwner_ == box) return;
    auto selected = SendMessageW(box, CB_GETCURSEL, 0, 0);
    profiles_ = std::move(names);
    SendMessageW(box, CB_RESETCONTENT, 0, 0);
    for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
        auto number = std::to_wstring(i + 1);
        auto label = profiles_.empty() ? tr(L"Slot ", L"槽位 ") + number :
            number + L" · " + (profiles_[i].empty() ? tr(L"Empty", L"空闲") : displaySsid(profiles_[i]));
        SendMessageW(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    SendMessageW(box, CB_SETCURSEL, selected, 0);
}

void App::transferSettings(bool restore) {
    if (!picoInputsEditable()) return;
    auto session = session_;
    const auto path = p::root + L"\\PicoSettings.pws";
    const bool exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (restore && !exists) {
        prompt(hwnd_, tr(L"Place PicoSettings.pws in the folder that opens.", L"请将 PicoSettings.pws 放入即将打开的配置目录。"), L"PicoWisp", MB_ICONINFORMATION);
        ShellExecuteW(hwnd_, L"open", p::root.c_str(), nullptr, nullptr, SW_SHOW);
        return;
    }
    const auto question = restore ? tr(L"Replace this form with the backup? Review before saving to Pico.", L"用备份替换当前表单？检查后点击「保存到 Pico」才会生效。") :
        exists ? tr(L"Replace PicoSettings.pws with the current device settings? Wi-Fi credentials are excluded.", L"用设备当前配置覆盖 PicoSettings.pws？不含 Wi-Fi 名称和密码。") :
                 tr(L"Back up settings stored on the Pico? Unsaved edits and Wi-Fi credentials are excluded.", L"备份 Pico 上的配置？不含未保存的修改、Wi-Fi 名称和密码。");
    if (prompt(hwnd_, question, tr(L"Device settings", L"设备配置"), MB_YESNO | MB_DEFBUTTON2) != IDYES ||
        session_ != session || !picoInputsEditable()) return;
    auto bytes = settingsBackup(session->settings().values);
    bool ok = false;
    DWORD count = 0;
    if (restore) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            bytes.resize(bytes.size() + 1);
            ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) != 0;
            CloseHandle(file);
            bytes.resize(count);
            PicoSettings imported;
            ok = ok && readSettingsBackup(bytes, imported);
            if (ok) populatePicoSettings(&imported);
        }
    } else {
        wchar_t temp[MAX_PATH]{};
        if (p::root.size() < MAX_PATH - 14 && GetTempFileNameW(p::root.c_str(), L"pws", 0, temp)) {
            HANDLE file = CreateFileW(temp, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, 0, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) && count == bytes.size() && FlushFileBuffers(file);
                CloseHandle(file);
                ok = ok && MoveFileExW(temp, path.c_str(), exists ? MOVEFILE_REPLACE_EXISTING : 0);
            }
            if (!ok) DeleteFileW(temp);
        }
        if (ok) ShellExecuteW(hwnd_, L"open", p::root.c_str(), nullptr, nullptr, SW_SHOW);
    }
    picoMessageColor_ = ok ? theme::kTextSecondary : theme::kError;
    picoMessage_ = restore ? (ok ? tr(L"Review before saving to Pico.", L"已载入，请检查后保存到 Pico。") : tr(L"Unreadable or invalid backup.", L"无法读取备份或格式无效。")) :
                             (ok ? tr(L"Saved PicoSettings.pws", L"已备份到 PicoSettings.pws") : tr(L"Backup failed.", L"备份写入失败。"));
    updateUiState();
}

void App::populatePicoSettings(const PicoSettings* imported) {
    refreshProfiles();
    PicoSettings current = imported ? *imported : session_ ? session_->settings() : PicoSettings{};
    const auto& s = current.values;
    for (int i = 0; i < FieldCount; ++i) {
        if (settingCheckbox(i)) SendMessageW(inputs_[i], BM_SETCHECK, BST_UNCHECKED, 0);
        else if (settingEdit(i)) SetWindowTextW(inputs_[i], L"");
        else SendMessageW(inputs_[i], CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
    }
    auto number = [&](int i, int n) { SetWindowTextW(inputs_[i], std::to_wstring(n).c_str()); };
    wchar_t hex[5];
    swprintf_s(hex, L"%04X", static_cast<unsigned>(pw_vid(&s)));
    SetWindowTextW(inputs_[UsbVid], hex);
    swprintf_s(hex, L"%04X", static_cast<unsigned>(pw_pid(&s)));
    SetWindowTextW(inputs_[UsbPid], hex);
    SetWindowTextW(inputs_[Manufacturer], usbManufacturerText(s).c_str());
    number(Tunnels, s.max_connections);
    number(JoinTime, s.join_seconds);
    number(RetryTime, s.retry_seconds);
    number(TcpTime, s.tcp_seconds);
    SendMessageW(inputs_[Power], CB_SETCURSEL, s.wifi_power_save, 0);
    SendMessageW(inputs_[Led], CB_SETCURSEL, s.led, 0);
    SendMessageW(inputs_[Region], CB_SETCURSEL, s.region, 0);
    SendMessageW(inputs_[SignalTime], CB_SETCURSEL, s.rssi_ticks - 1, 0);
    SendMessageW(inputs_[Profile], CB_SETCURSEL, s.profile, 0);
    SendMessageW(inputs_[AutoJoin], BM_SETCHECK, s.auto_connect, 0);
    SendMessageW(inputs_[Reconnect], BM_SETCHECK, s.reconnect, 0);
    int i = Address;
    for (auto bytes : {s.ip, s.mask, s.gateway, s.dns}) {
        wchar_t text[16]{};
        if (pw_ipv4(bytes)) InetNtopW(AF_INET, bytes, text, 16);
        SetWindowTextW(inputs_[i++], text);
    }
}

void App::savePicoSettings() {
    if (!picoInputsEditable()) return;
    auto previous = session_->settings().values;
    auto next = previous;
    auto invalid = [&](int i, const wchar_t* message) {
        picoMessage_ = message;
        picoMessageColor_ = theme::kError;
        updateUiState();
        SetFocus(inputs_[i]);
        SendMessageW(inputs_[i], EM_SETSEL, 0, -1);
    };
    auto number = [&](int i, uint8_t& value, int low, int high) {
        uint16_t n = 0;
        if (!parsePortText(controlText(inputs_[i]), n) || n < low || n > high) {
            invalid(i, tr(L"Enter a number in the indicated range.", L"请输入指定范围内的数字。"));
            return false;
        }
        value = static_cast<uint8_t>(n);
        return true;
    };
    auto parseUsbId = [&](int i, uint8_t out[2]) {
        auto text = controlText(inputs_[i]);
        auto value = wcstoul(text.c_str(), nullptr, 16);
        if (text.size() != 4 || text.find_first_not_of(L"0123456789abcdefABCDEF") != std::wstring::npos ||
            !value || value >= 0xffff) {
            invalid(i, i == UsbVid ? tr(L"USB VID: 0001–FFFE", L"USB VID 范围：0001–FFFE")
                                   : tr(L"USB PID: 0001–FFFE", L"USB PID 范围：0001–FFFE"));
            return false;
        }
        out[0] = static_cast<uint8_t>(value);
        out[1] = static_cast<uint8_t>(value >> 8);
        return true;
    };
    if (!parseUsbId(UsbVid, next.vid) || !parseUsbId(UsbPid, next.pid)) return;
    if (!setUsbManufacturer(next, trimText(controlText(inputs_[Manufacturer])))) {
        invalid(Manufacturer, tr(L"Manufacturer: 1–32 printable characters", L"厂商字符串：1–32 个可显示字符"));
        return;
    }
    if (!number(Tunnels, next.max_connections, 1, 128) || !number(JoinTime, next.join_seconds, 10, 60) ||
        !number(RetryTime, next.retry_seconds, 1, 10) || !number(TcpTime, next.tcp_seconds, 5, 60)) return;
    auto choice = [&](int i) { return static_cast<uint8_t>(SendMessageW(inputs_[i], CB_GETCURSEL, 0, 0)); };
    auto checked = [&](int i) { return SendMessageW(inputs_[i], BM_GETCHECK, 0, 0) == BST_CHECKED; };
    next.wifi_power_save = choice(Power);
    next.led = choice(Led);
    next.region = choice(Region);
    next.profile = choice(Profile);
    next.rssi_ticks = choice(SignalTime) + 1;
    next.auto_connect = checked(AutoJoin);
    next.reconnect = checked(Reconnect);
    bool forget = checked(Forget);
    int i = Address;
    for (auto bytes : {next.ip, next.mask, next.gateway, next.dns}) {
        auto text = trimText(controlText(inputs_[i]));
        IN_ADDR addr{};
        if (!text.empty() && (InetPtonW(AF_INET, text.c_str(), &addr) != 1 || addr.S_un.S_addr == 0)) {
            invalid(i, tr(L"Enter an IPv4 address or leave the field blank.", L"请输入 IPv4 地址或留空。"));
            return;
        }
        std::memcpy(bytes, &addr, 4);
        ++i;
    }
    if (!pw_settings_valid(&next)) {
        invalid(Address, L"Check IP, mask, gateway and DNS. Clear all four for DHCP.");
        return;
    }
    if (forget) {
        std::wstring question = tr(L"Erase Wi-Fi credentials in slot ", L"是否清除槽位 ") + std::to_wstring(next.profile + 1) +
                                tr(L"? This disconnects that network.", L" 的 Wi-Fi 凭据？这会断开对应网络。");
        if (prompt(hwnd_, question.c_str(), tr(L"Forget network", L"忘记网络"), MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) return;
        if (!picoInputsEditable()) return;
    }
    picoBusy_ = true;
    updateUiState();
    auto session = session_;
    uint64_t generation = sessionGeneration_.load();
    launchWorker([this, session, generation, previous, next, forget]() {
        WorkResult result;
        result.kind = WorkKind::PicoSettings;
        result.generation = generation;
        result.forgot = forget;
        result.reboot = pw_vid(&next) != pw_vid(&previous) || pw_pid(&next) != pw_pid(&previous) ||
                        std::memcmp(next.manufacturer, previous.manufacturer, sizeof(next.manufacturer)) != 0 ||
                        next.region != previous.region || pw_ipv4(next.ip) != pw_ipv4(previous.ip) ||
                        pw_ipv4(next.mask) != pw_ipv4(previous.mask) || pw_ipv4(next.gateway) != pw_ipv4(previous.gateway) ||
                        pw_ipv4(next.dns) != pw_ipv4(previous.dns);
        result.reconnectSerial = previous.max_connections != next.max_connections;
        result.ok = session->setDeviceSettings(next, forget, result.error);
        pushResult(std::move(result));
    });
}

bool App::picoInputsEditable() const {
    return !serialBusy_ && !picoBusy_ && !scanning_ && !wifiCommandBusy_ && session_ && session_->isOpen();
}

const wchar_t* wifiErrorText(WifiError error) {
    switch (error) {
        case WifiError::Auth: return tr(L"Authentication failed. Check password.", L"认证失败，请检查密码");
        case WifiError::NotFound: return tr(L"Network not found", L"未找到网络");
        case WifiError::Timeout: return tr(L"Connection timed out", L"连接超时");
        case WifiError::Flash: return tr(L"Could not save Wi-Fi credentials", L"无法保存 Wi-Fi 凭据");
        case WifiError::Driver: return tr(L"Wi-Fi driver error", L"Wi-Fi 驱动错误");
        default: return tr(L"Unknown error", L"未知错误");
    }
}

void App::probeWifiStatus() {
    if (exiting_ || serialBusy_ || wifiConnected_ || !session_ || !session_->isOpen()) return;
    const auto now = GetTickCount64();
    if (now - lastStatusMs_ < 5000 || now - lastProbeMs_ < 5000) return;
    auto status = session_->status();
    if (status && status->state != WifiState::Connecting) return;

    // Status is normally pushed only on changes. Probe a silent join off the UI thread.
    lastProbeMs_ = now;
    launchWorker([session = session_] { session->requestStatus(); });
    if (!statusStale_ && now - lastStatusMs_ >= 15000) {
        statusStale_ = true;
        appendLog(tr(L"No device status reply for 15 s.", L"设备已 15 秒未回复状态请求。"));
        updateUiState();
    }
}

void App::updateUiState() {
    if (!hwnd_) return;
    bool open = session_ && session_->isOpen();
    std::optional<PicoStatus> status = session_ ? session_->status() : std::nullopt;
    bool hasPort = SendMessageW(portCombo_, CB_GETCURSEL, 0, 0) != CB_ERR;

    EnableWindow(portCombo_, !open && !serialBusy_);
    EnableWindow(refreshButton_, !open && !serialBusy_);
    EnableWindow(connectButton_, !picoBusy_ && !serialBusy_ && (open || hasPort));
    SetWindowTextW(connectButton_, serialBusy_ ? serialBusyLabel_.c_str() : open ? tr(L"Disconnect", L"断开") : tr(L"Connect", L"连接"));
    std::wstring connectionText = serialBusy_ ? serialBusyLabel_ : open ? tr(L"●  USB connected", L"●  USB 已连接") : tr(L"USB disconnected", L"USB 未连接");
    connectionColor_ = (open && !serialBusy_) ? theme::kSuccess : serialBusy_ ? theme::kWarning : theme::kTextSecondary;
    SetWindowTextW(connectionLabel_, connectionText.c_str());

    // A scan on an existing connection must survive periodic status updates.
    bool connected = open && status && status->isConnected();
    bool joined = connected && (!wifiConnected_ || (wifiDlgConnecting_ && status->ssid == wifiDlgExpectedSsid_));
    wifiConnected_ = connected;
    if (!open || joined) clearNetworks();

    bool connecting = status && status->state == WifiState::Connecting;
    bool wifiBusy = connecting || scanning_ || wifiCommandBusy_ || serialBusy_ || picoBusy_;
    bool showingNetworks = ListView_GetItemCount(networkView_) > 0;
    SetWindowTextW(scanButton_, scanning_ ? tr(L"Scan...", L"扫描中…") :
                    showingNetworks ? tr(L"Hide list", L"隐藏列表") : tr(L"Scan", L"扫描"));
    EnableWindow(scanButton_, open && status.has_value() && !wifiBusy);
    EnableWindow(wifiDisconnectButton_, open && !wifiBusy && status &&
                                             (status->state == WifiState::Connected || status->state == WifiState::Failed));
    EnableWindow(networkView_, open && !wifiBusy);
    EnableWindow(networkBar_, open && !wifiBusy);
    std::wstring wifiText;
    COLORREF wifiColor = theme::kTextSecondary;
    if (!open) {
        wifiText = tr(L"Not connected", L"未连接");
    } else if (statusStale_ && (!status || connecting)) {
        wifiText = tr(L"No status reply. Reconnect USB.", L"设备未响应，请重连 USB");
        wifiColor = theme::kError;
    } else if (!status) {
        wifiText = tr(L"Waiting for device status...", L"正在等待设备状态…");
    } else {
        switch (status->state) {
            case WifiState::Unconfigured:
                wifiText = tr(L"Not configured", L"未配置");
                break;
            case WifiState::Disconnected:
                wifiText = tr(L"Disconnected", L"已断开");
                break;
            case WifiState::Connecting:
                wifiText = status->ssid.empty() ? tr(L"Connecting...", L"正在连接…") : tr(L"Connecting to ", L"正在连接 ") + displaySsid(status->ssid) + L"…";
                wifiColor = theme::kWarning;
                break;
            case WifiState::Connected: {
                wifiText = displaySsid(status->ssid);
                wifiColor = theme::kSuccess;
                break;
            }
            case WifiState::Failed:
                wifiText = tr(L"Connection failed: ", L"连接失败：") + std::wstring(wifiErrorText(status->error));
                wifiColor = theme::kError;
                break;
            default:
                wifiText = tr(L"Unknown status", L"未知状态");
                break;
        }
    }
    wifiStatusColor_ = wifiColor;
    SetWindowTextW(wifiStatusLabel_, wifiText.c_str());

    bool proxyFieldsEditable = !proxy_ && !proxyBusy_;
    for (int i = p::Limit; i <= p::Lan; ++i) EnableWindow(pref_[i], proxyFieldsEditable);
    EnableWindow(pref_[p::ClearExit], !p::value[p::Private]);
    EnableWindow(reset_, groupIndex_ != p::Proxy || proxyFieldsEditable);
    EnableWindow(proxyAddressEdit_, proxyFieldsEditable);
    EnableWindow(proxyPortEdit_, proxyFieldsEditable);
    updateProxyInfo();

    bool picoEditable = picoInputsEditable();
    for (HWND control : inputs_) EnableWindow(control, picoEditable);
    EnableWindow(backup_, picoEditable);
    EnableWindow(restore_, picoEditable);
    EnableWindow(picoSaveButton_, picoEditable);
    if (!open) {
        SetWindowTextW(picoMessageLabel_, tr(L"Connect a Pico to edit its settings.", L"连接 Pico 后可编辑设备设置。"));
        picoMessageColor_ = theme::kTextSecondary;
    } else if (picoBusy_) {
        SetWindowTextW(picoMessageLabel_, tr(L"Saving...", L"正在保存…"));
        picoMessageColor_ = theme::kWarning;
    } else {
        SetWindowTextW(picoMessageLabel_, picoMessage_.c_str());
    }

    if (wifiDialog_ && wifiDlgConnecting_ && session_ && open) {
        if (status && status->isConnected() && status->ssid == wifiDlgExpectedSsid_) {
            appendLog(L"Wi-Fi connected to " + displaySsid(wifiDlgExpectedSsid_) + L".");
            wifiDlgConnecting_ = false;
            destroyWifiDialog();
        } else if (status && status->state == WifiState::Connecting) {
            wifiDlgSawConnecting_ = true;
            SetWindowTextW(wifiDlgStatus_, statusStale_ ? wifiText.c_str() : tr(L"Connecting...", L"正在连接…"));
        } else if (status && status->state == WifiState::Failed && wifiDlgSawConnecting_) {
            wifiDlgConnecting_ = false;
            enableWifiDialogInputs(true);
            SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 1);
            SetWindowTextW(wifiDlgStatus_, wifiErrorText(status->error));
            InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
            if (wifiDlgPassword_) {
                SetFocus(wifiDlgPassword_);
                SendMessageW(wifiDlgPassword_, EM_SETSEL, 0, -1);
            }
        }
    }

    for (HWND control : {connectionLabel_, wifiStatusLabel_, proxyInfoLabel_, proxyStatsLabel_, trafficStatsLabel_, picoMessageLabel_, scanButton_,
                         connectButton_, wifiDisconnectButton_,
                         networkView_}) {
        if (control) InvalidateRect(control, nullptr, IsWindowVisible(control) && control == networkView_ ? FALSE : TRUE);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
    updateTrayIcon();
}

void App::addTrayIcon() {
    if (!hwnd_ || trayAdded_) return;
    tray_ = {};
    tray_.cbSize = sizeof(tray_);
    tray_.hWnd = hwnd_;
    tray_.uID = kTrayIconId;
    tray_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    tray_.uCallbackMessage = kTrayCallbackMessage;
    tray_.hIcon = iconTray_ ? iconTray_ : iconSmall_ ? iconSmall_ : LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(tray_.szTip, L"PicoWisp", static_cast<int>(std::size(tray_.szTip)));
    // Explorer may still own the icon after a failed tip update or TaskbarCreated.
    SetLastError(ERROR_SUCCESS);
    if (!Shell_NotifyIconW(NIM_ADD, &tray_)) {
        DWORD error = GetLastError();
        if (!Shell_NotifyIconW(NIM_MODIFY, &tray_)) {
            ++trayFailures_;
            SetTimer(hwnd_, kTrayCheckTimerId, trayFailures_ < 4 ? 2000 : 30000, nullptr);
            if (trayFailures_ == 4) {
                std::wstring reason = tr(L"Tray unavailable. Retrying automatically.", L"托盘暂不可用，正在自动重试。");
                if (error) reason += L" (NIM_ADD: " + std::to_wstring(error) + L")";
                appendLog(reason);
            }
            if (trayFailures_ >= 4 && !IsWindowVisible(hwnd_)) showMainWindow();
            return;
        }
    }
    trayFailures_ = 0;
    SetTimer(hwnd_, kTrayCheckTimerId, 30000, nullptr);
    trayAdded_ = true;
}

void App::removeTrayIcon() {
    if (trayAdded_) Shell_NotifyIconW(NIM_DELETE, &tray_);
    trayAdded_ = false;
}

void App::updateTrayIcon() {
    if (!trayAdded_) return;
    std::wstring tip = L"PicoWisp";
    if (proxy_) {
        tip += L" \u00B7 proxy " + utf8ToWide(proxy_->bindAddress()) + L":" + std::to_wstring(proxy_->port());
    } else {
        tip += browserProxy_ ? tr(L" · browser only", L" · 仅浏览器") : tr(L" · proxy stopped", L" · 代理已停止");
    }
    if ((proxy_ || browserProxy_) && p::value[p::TraySpeed] && !traffic_.empty())
        tip += L"\n↓ " + speedText(traffic_.back().down) + L"  ↑ " + speedText(traffic_.back().up);
    NOTIFYICONDATAW data = tray_;
    data.uFlags = NIF_TIP;
    lstrcpynW(data.szTip, tip.c_str(), static_cast<int>(std::size(data.szTip)));
    if (!Shell_NotifyIconW(NIM_MODIFY, &data)) {
        trayAdded_ = false;
        addTrayIcon();

    }
}

void App::showMainWindow() {
    if (!hwnd_) return;
    if (IsIconic(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
    } else {
        ShowWindow(hwnd_, SW_SHOW);
    }
    SetForegroundWindow(hwnd_);
}

void App::hideToTray() {
    if (!hwnd_) return;
    if (!trayAdded_) {
        requestExit();
        return;
    }
    ShowWindow(hwnd_, SW_HIDE);
}

void App::showTrayMenu(HWND anchor, bool dropdown) {
    if (!hwnd_ || popup_) return;
    WNDCLASSW wc{};
    wc.lpfnWndProc = menuProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PicoWispCommandMenu";
    wc.style = CS_DROPSHADOW;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

    commands_.clear();
    int height = S(5), width = S(dropdown ? 100 : 184);
    dropOwner_ = dropdown ? anchor : nullptr;
    selectedRow_ = dropdown ? static_cast<int>(SendMessageW(anchor, CB_GETCURSEL, 0, 0)) : -1;
    firstRow_ = 0;
    menuPressed_ = false;
    thumbOffset_ = -1;
    HDC dc = GetDC(hwnd_);
    auto old = SelectObject(dc, fontBody_);
    auto add = [&](UINT id, const wchar_t* text, bool enabled = true) {
        SIZE size{};
        GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
        width = std::max(width, static_cast<int>(size.cx) + S(48));
        int bottom = height + S(id ? 28 : 9);
        commands_.push_back({id, text, enabled && id != 0, height, bottom});
        height = bottom;
    };
    if (dropdown) {
        auto n = SendMessageW(anchor, CB_GETCOUNT, 0, 0);
        for (int i = 0; i < n; ++i) {
            auto len = SendMessageW(anchor, CB_GETLBTEXTLEN, i, 0);
            std::wstring text(len + 1, L'\0');
            SendMessageW(anchor, CB_GETLBTEXT, i, reinterpret_cast<LPARAM>(text.data()));
            add(i + 1, text.c_str());
        }
    } else {
        if (!anchor) add(IDM_TRAY_TOGGLE, IsWindowVisible(hwnd_) && trayAdded_ ? tr(L"Hide PicoWisp", L"隐藏 PicoWisp") : tr(L"Show PicoWisp", L"显示 PicoWisp"));
        add(IDM_DETAILS, tr(L"Network details", L"网络详情"));
        add(IDM_CONNECTIONS, tr(L"Connection details", L"连接详情"));
        add(IDM_MINI, mini_ ? tr(L"Expand window", L"展开窗口") : tr(L"Mini window", L"迷你窗口"));
        bool browserOpen = browser_ && browser_->isOpen();
        add(IDM_TRAY_BROWSER, browserOpen ? tr(L"Close browser", L"关闭浏览器") : tr(L"Open browser", L"打开浏览器"),
            browserOpen || canBrowse());
        add(IDM_TRAY_PROXY, proxy_ ? tr(L"Stop proxy", L"停止代理") : tr(L"Start proxy", L"启动代理"), proxy_ ? !proxyBusy_ : canStartProxy());
        add(0, L"");
        add(IDM_RECORD, tr(L"Record performance CSV", L"自动记录性能 CSV"));
        add(IDM_REPORTS, tr(L"Open reports folder", L"打开报告目录"));
        add(0, L"");
        add(IDM_TRAY_BOOTSEL, tr(L"Enter BOOTSEL mode…", L"进入刷机模式…"), canBootsel());
        add(IDM_TRAY_ABOUT, tr(L"About", L"关于"));
        add(IDM_TRAY_EXIT, tr(L"Exit", L"退出"));
    }
    SelectObject(dc, old);
    ReleaseDC(hwnd_, dc);
    height += S(5);
    POINT pt{};
    GetCursorPos(&pt);
    RECT r{pt.x, pt.y, pt.x, pt.y};
    if (anchor) GetWindowRect(anchor, &r);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& work = monitor.rcWork;
    if (commands_.empty()) { dropOwner_ = nullptr; return; }
    pageRows_ = static_cast<int>(commands_.size());
    if (dropdown) {
        width = std::min<int>(work.right - work.left, std::max<int>(r.right - r.left, std::min(width, S(410))));
        int room = std::max(work.bottom - r.bottom, r.top - work.top) - S(14);
        pageRows_ = std::min(pageRows_, std::clamp(room / S(28), 1, 9));
        height = 2 * S(5) + pageRows_ * S(28);
        firstRow_ = std::clamp(selectedRow_ - pageRows_ / 2, 0, static_cast<int>(commands_.size()) - pageRows_);
    }
    int x = anchor && !dropdown ? r.right - width : r.left;
    int y = r.bottom + S(3);
    if (y + height > work.bottom) y = r.top - height - S(3);
    x = std::max<int>(work.left, std::min<int>(x, work.right - width));
    y = std::max<int>(work.top, std::min<int>(y, work.bottom - height));
    hotCommand_ = selectedRow_;
    popup_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, wc.lpszClassName, L"PicoWisp",
        WS_POPUP, x, y, width, height, dropdown ? GetParent(anchor) : hwnd_, nullptr, instance_, this);
    if (!popup_) { dropOwner_ = nullptr; return; }
    HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1, S(12), S(12));
    if (region && !SetWindowRgn(popup_, region, FALSE)) DeleteObject(region);
    ShowWindow(popup_, SW_SHOW);
    SetForegroundWindow(popup_);
    SetFocus(popup_);
    GetCursorPos(&menuCursor_);
    ScreenToClient(popup_, &menuCursor_);
    SetCapture(popup_);
}

LRESULT CALLBACK App::menuProc(HWND window, UINT msg, WPARAM key, LPARAM param) {
    auto self = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        self = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(param)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(window, msg, key, param);
    auto& rows = self->commands_;
    auto& hot = self->hotCommand_;
    auto S = [self](int n) { return self->S(n); };
    auto& first = self->firstRow_;
    int page = self->pageRows_;
    auto choose = [&](int i) {
        if (i >= 0) first = std::clamp(first, std::max(0, i - page + 1), i);
        if (hot != i) { hot = i; InvalidateRect(window, nullptr, FALSE); }
    };
    auto close = [&](UINT command = 0) {
        if (self->popup_ != window) return;
        HWND owner = self->dropOwner_;
        self->dropOwner_ = nullptr;
        self->popup_ = nullptr;
        if (GetCapture() == window) ReleaseCapture();
        DestroyWindow(window);
        if (owner) {
            HWND parent = GetParent(owner);
            if (GetForegroundWindow() == parent) SetFocus(owner);
            if (command && IsWindowEnabled(owner) && command <= rows.size()) {
                // The serial-port list may change while the popup is open.
                auto index = command - 1;
                auto len = SendMessageW(owner, CB_GETLBTEXTLEN, index, 0);
                if (len < 0) return;
                std::wstring text(len + 1, L'\0');
                SendMessageW(owner, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(text.data()));
                if (rows[index].label != text.c_str() || SendMessageW(owner, CB_GETCURSEL, 0, 0) == index) return;
                SendMessageW(owner, CB_SETCURSEL, index, 0);
                SendMessageW(parent, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(owner), CBN_SELCHANGE), reinterpret_cast<LPARAM>(owner));
            }
        } else if (command) PostMessageW(self->hwnd_, WM_APP_MENU, command, 0);
    };
    RECT bounds{};
    GetClientRect(window, &bounds);
    int extra = static_cast<int>(rows.size()) - page;
    int track = page * S(28);
    int thumb = extra ? std::max(S(16), MulDiv(track, page, extra + page)) : 0;
    int top = extra ? S(5) + MulDiv(first, track - thumb, extra) : 0;
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_NCDESTROY:
            if (self->popup_ == window) self->popup_ = nullptr;
            break;
        case WM_CANCELMODE: case WM_CAPTURECHANGED: case WM_CLOSE:
            close(); return 0;
        case WM_ACTIVATE:
            if (LOWORD(key) == WA_INACTIVE) { close(); return 0; }
            break;
        case WM_KEYDOWN: {
            int n = static_cast<int>(rows.size());
            if (key == VK_ESCAPE || key == VK_TAB || key == VK_F4) close();
            else if (self->dropOwner_ && (key == VK_PRIOR || key == VK_NEXT))
                choose(std::clamp((hot < 0 ? first : hot) + (key == VK_PRIOR ? -page : page), 0, n - 1));
            else if (key == VK_RETURN || key == VK_SPACE) {
                if (hot >= 0) close(rows[hot].id);
            } else if (key == VK_UP || key == VK_DOWN || key == VK_HOME || key == VK_END) {
                int direction = key == VK_UP || key == VK_END ? -1 : 1;
                int i = hot;
                if (key == VK_HOME || key == VK_END) i = direction == 1 ? -1 : 0;
                else if (i < 0) i = direction == 1 ? first - 1 : first + page;
                do { i = (i + direction + n) % n; } while (!rows[i].enabled);
                choose(i);
            }
            return 0;
        }
        case WM_MOUSEWHEEL:
            if (self->dropOwner_) {
                first = std::clamp(first + (GET_WHEEL_DELTA_WPARAM(key) > 0 ? -3 : 3), 0, static_cast<int>(rows.size()) - page);
                hot = -1;
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_RBUTTONDOWN:
        case WM_LBUTTONUP: case WM_RBUTTONUP: {
            POINT pt{static_cast<short>(LOWORD(param)), static_cast<short>(HIWORD(param))};
            // Capture and activation may synthesize movement over a keyboard selection.
            if (msg == WM_MOUSEMOVE && pt.x == self->menuCursor_.x && pt.y == self->menuCursor_.y) return 0;
            self->menuCursor_ = pt;
            bool inside = PtInRect(&bounds, pt);
            if (extra && inside && pt.x >= bounds.right - S(10) && msg == WM_LBUTTONDOWN)
                self->thumbOffset_ = pt.y >= top && pt.y < top + thumb ? pt.y - top : thumb / 2;
            if (self->thumbOffset_ >= 0) {
                first = std::clamp(MulDiv(pt.y - S(5) - self->thumbOffset_, extra, track - thumb), 0, extra);
                if (msg == WM_LBUTTONUP) self->thumbOffset_ = -1;
                hot = -1;
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            }
            if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) self->menuPressed_ = true;
            if (self->dropOwner_ && !self->menuPressed_ && (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP)) return 0;
            pt.y += first * S(28);
            int hit = -1;
            if (inside) for (int i = first; i < first + page; ++i) {
                if (rows[i].enabled && pt.y >= rows[i].top && pt.y < rows[i].bottom) { hit = i; break; }
            }
            choose(hit);
            if (!inside && msg != WM_MOUSEMOVE) close();
            else if ((msg == WM_LBUTTONUP || msg == WM_RBUTTONUP) && hit >= 0) close(rows[hit].id);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC target = BeginPaint(window, &ps);
            auto& buffer = self->menuBuffer_;
            bool buffered = buffer.ensure(target, bounds.right, bounds.bottom);
            HDC dc = buffered ? buffer.dc : target;
            int saved = SaveDC(dc);
            theme::roundedBox(dc, bounds, S(12), theme::kSurface, theme::kBorder);
            SetBkMode(dc, TRANSPARENT);
            SelectObject(dc, self->fontBody_);
            for (int i = first; i < first + page; ++i) {
                const auto& row = rows[i];
                RECT r{S(5), row.top - first * S(28), bounds.right - S(5), row.bottom - first * S(28)};
                if (!row.id) {
                    r.top = (r.top + r.bottom) / 2; r.bottom = r.top + 1;
                    r.left += S(8); r.right -= S(8);
                    FillRect(dc, &r, self->dividerBrush_);
                    continue;
                }
                if (hot == i) theme::roundedBox(dc, r, S(8), theme::kSecondaryHover, theme::kSecondaryHover);
                r.left += S(7);
                if (i == self->selectedRow_ || (row.id == IDM_RECORD && self->recording_)) {
                    SetTextColor(dc, theme::kAccent);
                    DrawTextW(dc, L"✓", -1, &r, DT_SINGLELINE | DT_VCENTER);
                }
                r.left += S(18);
                SetTextColor(dc, !row.enabled ? theme::kTextDisabled : row.id == IDM_TRAY_EXIT ? theme::kError : theme::kText);
                r.right -= S(7);
                DrawTextW(dc, row.label.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            }
            if (extra) {
                RECT grip{bounds.right - S(6), top, bounds.right - S(2), top + thumb};
                auto color = self->thumbOffset_ >= 0 ? theme::kAccent : theme::kInputBorder;
                theme::roundedBox(dc, grip, S(4), color, color);
            }
            RestoreDC(dc, saved);
            if (buffered) BitBlt(target, 0, 0, bounds.right, bounds.bottom, dc, 0, 0, SRCCOPY);
            EndPaint(window, &ps);
            return 0;
        }
    }
    return DefWindowProcW(window, msg, key, param);
}

void App::onTrayMessage(LPARAM event) {
    if (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) {
        showMainWindow();
    } else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU) {
        showTrayMenu();
    }
}

void App::saveSamples() {
    if (!recording_ || !session_) return;
    auto generation = sessionGeneration_.load();
    bool fresh = capturePath_.empty() || generation != recordedGeneration_;
    auto csv = session_->performanceReport(recordedThrough_, fresh);
    if (csv.empty()) return;
    auto stamp = lastSampleStamp(csv);
    if (fresh) {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        wchar_t name[100];
        swprintf_s(name, L"\\Reports\\%04u%02u%02u-%02u%02u%02u-%llu.csv", t.wYear, t.wMonth, t.wDay,
                   t.wHour, t.wMinute, t.wSecond, stamp);
        capturePath_ = p::root + name;
    }
    auto file = CreateFileW(capturePath_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                            fresh ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool saved = false;
    if (file != INVALID_HANDLE_VALUE) {
        auto data = wideToUtf8(csv);
        DWORD written = 0;
        saved = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
        CloseHandle(file);
    }
    if (!saved) {
        recording_ = false;
        prompt(hwnd_, tr(L"Recording stopped: cannot write CSV.", L"无法写入 CSV，已停止记录。"), L"PicoWisp", MB_ICONERROR);
        return;
    }
    recordedThrough_ = stamp;
    recordedGeneration_ = generation;
    if (fresh) appendLog(L"CSV: " + capturePath_);
}

void App::onTrayCommand(UINT command) {
    switch (command) {
        case IDM_TRAY_TOGGLE:
            if (IsWindowVisible(hwnd_) && trayAdded_) hideToTray();
            else showMainWindow();
            break;
        case IDM_TRAY_BROWSER:
            if (browser_ && browser_->isOpen()) closeBrowser();
            else browserClicked();
            break;
        case IDM_DETAILS:
            updateProxyInfo();
            updateDetails();
            details_->show(hwnd_);
            break;
        case IDM_CONNECTIONS:
            updateConnections();
            connections_->show(hwnd_);
            break;
        case IDM_MINI: toggleMini(); break;
        case IDM_TRAY_PROXY: proxyClicked(); break;
        case IDM_RECORD:
        case IDM_REPORTS: {
            if (command == IDM_RECORD && recording_) {
                saveSamples();
                recording_ = false;
                appendLog(tr(L"Recording stopped.", L"已停止记录。"));
                break;
            }
            auto dir = p::root + L"\\Reports";
            if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
                prompt(hwnd_, dir.c_str(), L"PicoWisp", MB_ICONERROR);
                break;
            }
            if (command == IDM_REPORTS) ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOW);
            else {
                recording_ = true;
                capturePath_.clear();
                recordedThrough_ = GetTickCount64();
                appendLog(tr(L"Recording performance CSV.", L"正在记录性能 CSV。"));
            }
            break;
        }
        case IDM_TRAY_BOOTSEL: {
            if (!canBootsel()) break;
            auto target = session_;
            if (prompt(hwnd_, tr(L"Restart Pico in BOOTSEL mode? Connections will close. Copy the UF2 to the RP2350 drive.",
                                      L"重启 Pico 进入刷机模式？当前连接会中断。请将 UF2 文件复制到随后出现的 RP2350 盘。"),
                            L"PicoWisp", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) break;
            if (target != session_ || !canBootsel() || !target->requestBootsel())
                prompt(hwnd_, tr(L"Could not send BOOTSEL request.", L"未能发送刷机请求。"), L"PicoWisp", MB_ICONERROR);
            break;
        }
        case IDM_TRAY_ABOUT:
            if (about_) about_->show(hwnd_);
            break;
        case IDM_TRAY_EXIT: requestExit(); break;
        default: break;
    }
}

void App::requestExit() {
    if (exiting_ || !hwnd_) return;
    saveSamples();
    exiting_ = true;
    if (GetFocus() && IsChild(hwnd_, GetFocus())) SetFocus(hwnd_);
    if (p::value[p::Remember]) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (GetWindowPlacement(hwnd_, &wp)) {
            auto r = mini_ ? fullPlacement_.rcNormalPosition : wp.rcNormalPosition;
            p::write(L"Left", std::to_wstring(r.left), L"Window");
            p::write(L"Top", std::to_wstring(r.top), L"Window");
            p::write(L"Width", std::to_wstring(r.right - r.left), L"Window");
            p::write(L"Height", std::to_wstring(r.bottom - r.top), L"Window");
        }
    }
    if (wifiDialog_) destroyWifiDialog();
    if (about_) about_->close();
    if (details_) details_->close();
    if (connections_) connections_->close();
    closeBrowser();
    if (proxy_) stopProxy(L"Shutting down");
    if (session_) {
        auto oldSession = session_;
        session_.reset();
        sessionPortName_.clear();
        sessionGeneration_.fetch_add(1);
        oldSession->close();
    }
    for (Worker& worker : workers_) {
        if (worker.thread.joinable()) worker.thread.join();
    }
    workers_.clear();
    removeTrayIcon();
    DestroyWindow(hwnd_);
}

void App::queueLog(const std::wstring& message) {
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        pendingLogs_.push_back(message);
    }
    if (hwnd_) PostMessageW(hwnd_, WM_APP_LOG, 0, 0);
}

void App::drainPendingLogs() {
    std::deque<std::wstring> batch;
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        batch.swap(pendingLogs_);
    }
    for (const std::wstring& message : batch) appendLog(message);
}

void App::appendLog(const std::wstring& message) {
    if (!logEdit_) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[16]{};
    swprintf_s(stamp, L"[%02u:%02u:%02u] ", now.wHour, now.wMinute, now.wSecond);
    bool error = message.starts_with(L"Client connection ended") || message.starts_with(L"No serial port" );
    for (auto token : {L"failed", L"error", L"Cannot", L"Could not", L"Invalid", L"disconnected:", L"timed out", L"closed "})
        error |= message.find(token) != message.npos;
    if (!error && (!p::value[p::Level] || (p::value[p::Level] == 1 && (message.starts_with(L"CONNECT ") || message.find(L" http://") != message.npos)))) return;
    std::wstring line = (p::value[p::Timestamp] ? std::wstring(stamp) : L"") + message + L"\r\n";
    if (p::value[p::Disk]) {
        auto path = p::root + L"\\activity.log";
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > 2097152)
            MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
        FILE* file = nullptr;
        if (!_wfopen_s(&file, path.c_str(), L"ab")) {
            auto data = wideToUtf8(line);
            fwrite(data.data(), 1, data.size(), file);
            fclose(file);
        }
    }
    // Only follow new events when the user is already at the end and not copying text.
    auto scroll = logScroll(logEdit_);
    DWORD start = 0, end = 0;
    SendMessageW(logEdit_, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
    bool follow = p::value[p::Follow] && start == end && (!scroll.nPage || scroll.nPos + static_cast<int>(scroll.nPage) > scroll.nMax);
    int first = static_cast<int>(SendMessageW(logEdit_, EM_GETFIRSTVISIBLELINE, 0, 0));
    int length = GetWindowTextLengthW(logEdit_);
    SendMessageW(logEdit_, EM_SETSEL, length, length);
    SendMessageW(logEdit_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
    length = GetWindowTextLengthW(logEdit_);
    constexpr int limits[] = {100,500,1000,2000};
    int rows = static_cast<int>(SendMessageW(logEdit_, EM_GETLINECOUNT, 0, 0)) - 1 - limits[p::value[p::Lines]];
    if (rows > 0) {
        int cut = static_cast<int>(SendMessageW(logEdit_, EM_LINEINDEX, rows, 0));
        SendMessageW(logEdit_, EM_SETSEL, 0, cut);
        SendMessageW(logEdit_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));
        first = std::max(0, first - rows);
        start -= std::min(start, static_cast<DWORD>(cut));
        end -= std::min(end, static_cast<DWORD>(cut));
        SendMessageW(logEdit_, EM_SETSEL, length - cut, length - cut);
    }
    if (follow) {
        SendMessageW(logEdit_, EM_SCROLLCARET, 0, 0);
    } else {
        SendMessageW(logEdit_, EM_SETSEL, start, end);
        SendMessageW(logEdit_, EM_LINESCROLL, 0, first - SendMessageW(logEdit_, EM_GETFIRSTVISIBLELINE, 0, 0));
    }
}

void App::launchWorker(std::function<void()> work) {
    for (auto it = workers_.begin(); it != workers_.end();) {
        if (it->done->load()) {
            if (it->thread.joinable()) it->thread.join();
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    Worker worker;
    worker.done = done;
    worker.thread = std::thread([work = std::move(work), done]() {
        work();
        done->store(true);
    });
    workers_.push_back(std::move(worker));
}

void App::pushResult(WorkResult result) {
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        results_.push_back(std::move(result));
    }
    if (hwnd_) PostMessageW(hwnd_, WM_APP_WORK, 0, 0);
}

void App::processResults() {
    std::deque<WorkResult> batch;
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        batch.swap(results_);
    }
    for (WorkResult& result : batch) {
        switch (result.kind) {

            case WorkKind::SerialOpen: {
                serialBusy_ = false;
                if (!session_ || result.generation != sessionGeneration_.load()) break;
                if (result.ok && session_->isOpen()) {
                    usbLost_ = false;
                    populatePicoSettings();
                    appendLog(L"Connected to " + sessionPortName_ + L" \u00B7 up to " +
                              std::to_wstring(session_->maxConnections()) + L" TCP tunnels");
                } else {
                    auto failed = session_;
                    session_.reset();
                    sessionPortName_.clear();
                    sessionGeneration_.fetch_add(1);
                    failed->close();
                    picoMessage_.clear();
                    appendLog(L"Serial connection failed: " + (result.ok ? std::wstring(L"connection lost") : result.error));
                    refreshPorts();
                }
                break;
            }
            case WorkKind::WifiConnect:
                wifiCommandBusy_ = false;
                if (session_ && result.generation == sessionGeneration_.load()) {
                    if (result.fromWifiDialog && wifiDialog_) {
                        if (!result.ok) {
                            wifiDlgConnecting_ = false;
                            enableWifiDialogInputs(true);
                            SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 1);
                            SetWindowTextW(wifiDlgStatus_, result.error.c_str());
                            InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
                        } else {
                            SetWindowTextW(wifiDlgStatus_, tr(L"Connecting...", L"正在连接…"));
                            wifiDlgSawConnecting_ = false;
                        }
                    }
                    if (!result.ok) appendLog(L"Wi-Fi connection failed: " + result.error);
                }
                break;
            case WorkKind::WifiDisconnect:
                wifiCommandBusy_ = false;
                if (session_ && result.generation == sessionGeneration_.load()) {
                    appendLog(result.ok ? tr(L"Wi-Fi disconnected.", L"Wi-Fi 已断开。") : L"Could not disconnect Wi-Fi: " + result.error);
                }
                break;
            case WorkKind::Scan:
                scanning_ = false;
                if (session_ && result.generation == sessionGeneration_.load()) {
                    if (result.ok) {
                        networks_ = std::move(result.networks);
                        populateNetworks(true);
                        appendLog(networks_.empty() ? tr(L"No networks found.", L"未发现网络。") : L"Found " + std::to_wstring(networks_.size()) + L" networks.");
                    } else {
                        appendLog(L"Wi-Fi scan failed: " + result.error);
                    }
                }
                break;
            case WorkKind::PicoSettings:
                picoBusy_ = false;
                if (session_ && result.generation == sessionGeneration_.load()) {
                    if (result.ok) {
                        populatePicoSettings();
                        picoMessageColor_ = theme::kSuccess;
                        picoMessage_ = result.reboot ? tr(L"Saved. Restart Pico to apply.", L"已保存。重启 Pico 后生效。") :
                                       result.reconnectSerial ? tr(L"Saved. Reconnect USB to apply the tunnel limit.", L"已保存。重新连接 USB 后隧道上限生效。") : tr(L"Saved to Pico.", L"已保存到 Pico。");
                        if (result.forgot) appendLog(L"Selected Wi-Fi slot cleared.");
                        appendLog(picoMessage_);
                    } else {
                        picoMessageColor_ = theme::kError;
                        picoMessage_ = result.error;
                        appendLog(L"Could not save Pico settings: " + result.error);
                    }
                }
                break;
        }
    }
    updateUiState();
}

void App::processLost() {
    LostEvent event;
    {
        std::lock_guard<std::mutex> lock(lostMutex_);
        if (!hasPendingLost_) return;
        event = pendingLost_;
        hasPendingLost_ = false;
    }
    if (exiting_ || serialBusy_) return;
    if (!session_ || event.generation != sessionGeneration_.load()) return;
    dropSession(event.message);
}

void App::dropSession(const std::wstring& reason) {
    // The Wi-Fi dialog belongs to the previous session. Keeping it would prevent automatic reconnection
    // and could submit a password to another device.
    destroyWifiDialog();
    wakeDeadline_ = 0;
    attempted_ = false;
    closeBrowser();
    auto lostSession = session_;
    session_.reset();
    sessionPortName_.clear();
    sessionGeneration_.fetch_add(1);
    lostSession->close();
    picoMessage_.clear();
    picoMessageColor_ = theme::kTextSecondary;
    appendLog(L"Serial port disconnected: " + reason);
    usbLost_ = true;
    if (proxy_) {
        resumeProxy_ = p::value[p::Restore] != 0;
        stopProxy(L"Serial port disconnected");
    }
    if (connections_) connections_->update(lostSession);
    refreshPorts();
}

void App::connectClicked() {
    if (serialBusy_) return;
    if (session_) {
        manualOff_ = true; resumeProxy_ = false;
        disconnectSerial();
        return;
    }
    std::wstring port = selectedPort();
    if (port.empty()) {
        appendLog(L"No serial port available. Check the USB connection and click Refresh.");
        return;
    }
    std::wstring portLabel = controlText(portCombo_);
    serialBusy_ = true;
    manualOff_ = false;
    serialBusyLabel_ = tr(L"Connecting...", L"正在连接…");
    updateUiState();
    appendLog(L"Connecting to " + portLabel + L"...");

    auto session = std::make_shared<PicoSession>();
    sessionGeneration_.fetch_add(1);
    uint64_t generation = sessionGeneration_.load();
    session->onStatus = [this, generation](const PicoStatus&) {
        if (!exiting_ && sessionGeneration_.load() == generation) {
            PostMessageW(hwnd_, WM_APP_STATUS, static_cast<WPARAM>(generation), 0);
        }
    };
    session->onLost = [this, generation](const std::wstring& error) {
        if (!exiting_ && sessionGeneration_.load() == generation) {
            {
                std::lock_guard<std::mutex> lock(lostMutex_);
                pendingLost_ = LostEvent{generation, error};
                hasPendingLost_ = true;
            }
            PostMessageW(hwnd_, WM_APP_LOST, 0, 0);
        }
    };
    wakeDeadline_ = 0;
    lastStatusMs_ = lastProbeMs_ = GetTickCount64();
    statusStale_ = false;
    renderedStatus_.reset();
    session_ = session;
    sessionPortName_ = portLabel;
    picoMessage_.clear();
    launchWorker([this, session, port, generation]() {
        WorkResult result;
        result.kind = WorkKind::SerialOpen;
        result.generation = generation;
        result.ok = session->open(port, result.maxConnections, result.error);
        if (result.ok && !session->isOpen()) {
            result.ok = false;
            result.error = L"Serial connection lost.";
        }
        pushResult(std::move(result));
    });
}

void App::disconnectSerial() {
    if (serialBusy_) return;
    serialBusy_ = true;
    serialBusyLabel_ = tr(L"Disconnecting...", L"正在断开…");
    updateUiState();
    closeBrowser();
    if (proxy_) stopProxy(L"Serial port disconnected");
    auto oldSession = session_;
    session_.reset();
    sessionPortName_.clear();
    sessionGeneration_.fetch_add(1);
    picoMessage_.clear();
    picoMessageColor_ = theme::kTextSecondary;
    if (oldSession) {
        oldSession->close();
        if (connections_) connections_->update(oldSession);
        appendLog(L"Serial port disconnected.");
    }
    serialBusy_ = false;
    refreshPorts();
}

void App::scanClicked() {
    if (scanning_ || serialBusy_ || !session_ || !session_->isOpen()) return;
    if (ListView_GetItemCount(networkView_) > 0) {
        clearNetworks();
        updateUiState();
        RedrawWindow(hwnd_, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
        return;
    }
    scanning_ = true;
    clearNetworks();
    updateUiState();
    appendLog(tr(L"Scanning for Wi-Fi networks...", L"正在扫描无线网络…"));
    auto session = session_;
    uint64_t generation = sessionGeneration_.load();
    launchWorker([this, session, generation]() {
        WorkResult result;
        result.kind = WorkKind::Scan;
        result.generation = generation;
        result.ok = session->scanNetworks(result.networks, result.error);
        pushResult(std::move(result));
    });
}


void App::showWifiPassword(bool reveal) {
    if (!wifiDlgPassword_ || !wifiDlgShow_) return;
    reveal = reveal && IsWindowEnabled(wifiDlgShow_) && GetWindowTextLengthW(wifiDlgPassword_);
    if (reveal == !SendMessageW(wifiDlgPassword_, EM_GETPASSWORDCHAR, 0, 0)) return;
    SendMessageW(wifiDlgPassword_, EM_SETPASSWORDCHAR, reveal ? 0 : 0x25CF, 0);
    SetWindowTextW(wifiDlgShow_, reveal ? tr(L"Hide password", L"隐藏密码") : tr(L"Show password", L"显示密码"));
    InvalidateRect(wifiDlgShow_, nullptr, FALSE);
    InvalidateRect(wifiDlgPassword_, nullptr, TRUE);
}

void App::enableWifiDialogInputs(bool enable) {
    if (!enable) showWifiPassword(false);
    if (!wifiDialog_) return;
    if (wifiDlgSsid_) EnableWindow(wifiDlgSsid_, enable);
    if (wifiDlgPassword_) EnableWindow(wifiDlgPassword_, enable);
    if (wifiDlgShow_) EnableWindow(wifiDlgShow_, enable && GetWindowTextLengthW(wifiDlgPassword_));
    if (wifiDlgSlot_) EnableWindow(wifiDlgSlot_, enable);
    if (wifiDlgConnect_) EnableWindow(wifiDlgConnect_, enable);
    if (wifiDlgCancel_) EnableWindow(wifiDlgCancel_, TRUE);
    InvalidateRect(wifiDlgSsid_, nullptr, TRUE);
    if (wifiDlgPassword_) InvalidateRect(wifiDlgPassword_, nullptr, TRUE);
    InvalidateRect(wifiDlgConnect_, nullptr, TRUE);
}

void App::createWifiDialog(const std::wstring& ssid, bool manual, bool openNetwork, bool saved) {
    if (!hwnd_) return;
    if (wifiDialog_) destroyWifiDialog();
    wifiDlgManual_ = manual;
    wifiDlgExpectedSsid_ = wideToUtf8(ssid);
    wifiDlgConnecting_ = false;
    wifiDlgSawConnecting_ = false;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &App::wifiDialogProc;
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"PicoWispWifiDialog";
        if (!RegisterClassExW(&wc)) return;
        registered = true;
    }
    DWORD style = WS_POPUP | WS_CLIPCHILDREN;
    const int statusY = openNetwork ? 92 : 124;
    RECT rect{0, 0, S(360), S(statusY + 114)};
    AdjustWindowRectExForDpi(&rect, style, FALSE, WS_EX_DLGMODALFRAME, static_cast<UINT>(dpi_));
    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;
    POINT pos = popupPosition(hwnd_, width, height);
    std::wstring title = tr(L"Connect to Wi-Fi", L"连接 Wi-Fi");
    wifiDialog_ = CreateWindowExW(WS_EX_DLGMODALFRAME, L"PicoWispWifiDialog", title.c_str(),
                                  style, pos.x, pos.y, width, height, hwnd_, nullptr, instance_, this);
    if (!wifiDialog_) return;
    addDismiss(wifiDialog_, instance_, dpi_);

    auto make = [&](const wchar_t* className, const wchar_t* text, DWORD controlStyle, int id, HFONT font, int px, int py, int pw, int ph) {
        HWND control = CreateWindowExW(0, className, text, WS_CHILD | WS_VISIBLE | controlStyle, S(px), S(py + 32), S(pw), S(ph),
                                       wifiDialog_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
        applyControlTheme(control, className, controlStyle);
        if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return control;
    };
    auto input = [&](const wchar_t* text, int id, int y, int limit, DWORD style) {
        HWND edit = make(L"EDIT", text, ES_LEFT | ES_AUTOHSCROLL | WS_TABSTOP | style, id, fontBody_, 95, y, id == IDC_WIFI_DLG_PASSWORD ? 214 : 246, 20);
        SendMessageW(edit, EM_SETLIMITTEXT, limit, 0);
        SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(S(6), S(6)));
        return edit;
    };
    constexpr DWORD labelStyle = SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE;
    wifiDlgSsidLabel_ = make(L"STATIC", L"Wi-Fi", labelStyle, IDC_WIFI_DLG_SSID_LABEL, fontLabel_, 25, 16, 67, 20);
    wifiDlgSsid_ = input(ssid.c_str(), IDC_WIFI_DLG_SSID, 16, 32, 0);
    if (!openNetwork) {
        wifiDlgPasswordLabel_ = make(L"STATIC", tr(L"Password", L"密码"), labelStyle, IDC_WIFI_DLG_PASSWORD_LABEL, fontLabel_, 25, 52, 67, 20);
        wifiDlgPassword_ = input(L"", IDC_WIFI_DLG_PASSWORD, 52, 64, ES_PASSWORD);
        wifiDlgShow_ = make(L"BUTTON", tr(L"Show password", L"显示密码"), BS_OWNERDRAW | WS_TABSTOP, IDC_WIFI_DLG_SHOW, fontBody_, 310, 50, 30, 24);
        if (saved) SendMessageW(wifiDlgPassword_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(tr(L"Saved", L"已保存")));
        EnableWindow(wifiDlgShow_, FALSE);
    }
    const int slotY = openNetwork ? 52 : 88;
    make(L"STATIC", tr(L"Save to", L"保存到"), labelStyle, IDC_WIFI_DLG_SLOT_LABEL, fontLabel_, 25, slotY, 67, 20);
    wifiDlgSlot_ = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_WIFI_DLG_SLOT,
                        fontBody_, 95, slotY - 4, 246, 110);
    SendMessageW(wifiDlgSlot_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(22));
    int preferred = -1;
    int active = session_ ? std::clamp<int>(session_->settings().values.profile, 0, static_cast<int>(PW_PROFILE_COUNT) - 1) : 0;
    if (saved) {
        for (unsigned i = 0; i < profiles_.size() && i < PW_PROFILE_COUNT; ++i) {
            if (!profiles_[i].empty() && displaySsid(profiles_[i]) == ssid) { preferred = static_cast<int>(i); break; }
        }
    }
    if (preferred < 0 && profiles_.size() == PW_PROFILE_COUNT) {
        for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
            if (profiles_[i].empty()) { preferred = static_cast<int>(i); break; }
        }
    }
    for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
        std::wstring label = std::to_wstring(i + 1) + L" · ";
        label += i < profiles_.size() && !profiles_[i].empty() ? displaySsid(profiles_[i]) : tr(L"Empty", L"空闲");
        SendMessageW(wifiDlgSlot_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    SendMessageW(wifiDlgSlot_, CB_SETCURSEL, preferred < 0 ? active : preferred, 0);
    wifiDlgStatus_ = make(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, IDC_WIFI_DLG_STATUS, fontSmall_, 18, statusY, 324, 34);
    wifiDlgCancel_ = make(L"BUTTON", tr(L"Cancel", L"取消"), BS_OWNERDRAW | WS_TABSTOP, IDCANCEL, fontBody_, 140, statusY + 38, 86, 28);
    wifiDlgConnect_ = make(L"BUTTON", tr(L"Connect", L"连接"), BS_OWNERDRAW | WS_TABSTOP, IDOK, fontBody_, 234, statusY + 38, 108, 28);
    if (saved) SetWindowTextW(wifiDlgStatus_, tr(L"Connect directly or type a new password.", L"可直接连接，输入新密码可更新。"));
    if (!manual) SendMessageW(wifiDlgSsid_, EM_SETREADONLY, TRUE, 0);
    if (openNetwork) {
        SetWindowTextW(wifiDlgStatus_, tr(L"This network is open.", L"此网络无需密码。"));
    }
    EnableWindow(hwnd_, FALSE);
    theme::titleBar(wifiDialog_);
    ShowWindow(wifiDialog_, SW_SHOW);
    UpdateWindow(wifiDialog_);
    if (!manual && !openNetwork) {
        SetFocus(wifiDlgPassword_);
    } else if (manual) {
        SetFocus(wifiDlgSsid_);
    } else {
        SetFocus(wifiDlgConnect_);
    }
}

void App::destroyWifiDialog() {
    if (!wifiDialog_) return;
    HWND dialog = wifiDialog_;
    wifiDlgConnecting_ = false;
    DestroyWindow(dialog);
}

LRESULT CALLBACK App::wifiDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    App* app = nullptr;
    if (message == WM_NCCREATE) {
        auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->wifiDialog_ = hwnd;
    } else {
        app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (app) return app->handleWifiDialogMessage(hwnd, message, wParam, lParam);
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT App::handleWifiDialogMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_APP_DROPDOWN:
            if (reinterpret_cast<HWND>(wParam) == wifiDlgSlot_ && IsWindowEnabled(wifiDlgSlot_))
                showTrayMenu(wifiDlgSlot_, true);
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) showWifiPassword(false);
            break;
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            UINT code = HIWORD(wParam);
            if (id == IDC_WIFI_DLG_PASSWORD && code == EN_CHANGE && wifiDlgShow_) {
                bool typed = GetWindowTextLengthW(wifiDlgPassword_) != 0;
                EnableWindow(wifiDlgShow_, typed);
                if (!typed) showWifiPassword(false);
                InvalidateRect(wifiDlgShow_, nullptr, FALSE);
            }
            if (id == IDC_WIFI_DLG_SLOT && code == CBN_SELCHANGE && wifiDlgStatus_ &&
                GetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA)) {
                SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 0);
                SetWindowTextW(wifiDlgStatus_, L"");
                return 0;
            }
            if ((id == IDC_WIFI_DLG_SSID || id == IDC_WIFI_DLG_PASSWORD) && code == EN_CHANGE &&
                wifiDlgStatus_ && GetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA)) {
                SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 0);
                SetWindowTextW(wifiDlgStatus_, L"");
                return 0;
            }
            if (id == IDC_WIFI_DLG_SHOW && code == BN_CLICKED) {
                showWifiPassword(SendMessageW(wifiDlgPassword_, EM_GETPASSWORDCHAR, 0, 0) != 0);
                return 0;
            }
            if ((id == IDC_WIFI_DLG_SSID || id == IDC_WIFI_DLG_PASSWORD) && (code == EN_SETFOCUS || code == EN_KILLFOCUS)) {
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (code == BN_CLICKED) {
                if (id == IDOK) {
                    wifiDialogConnect();
                    return 0;
                }
                if (id == IDCANCEL || id == kDismiss) {
                    destroyWifiDialog();
                    return 0;
                }
            }
            return 0;
        }
        case WM_DRAWITEM: {
            auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (item && item->CtlID == kDismiss) { drawDismiss(*item, dpi_); return TRUE; }
            if (item && item->CtlID == IDC_WIFI_DLG_SHOW) {
                HDC dc = item->hDC;
                int saved = SaveDC(dc);
                FillRect(dc, &item->rcItem, whiteBrush_);
                bool visible = !SendMessageW(wifiDlgPassword_, EM_GETPASSWORDCHAR, 0, 0);
                COLORREF ink = item->itemState & ODS_DISABLED ? theme::kTextDisabled :
                    visible || (item->itemState & (ODS_HOTLIGHT | ODS_FOCUS)) ? theme::kAccent : theme::kTextSecondary;
                int x = item->rcItem.right / 2, y = item->rcItem.bottom / 2;
                HPEN pen = CreatePen(PS_SOLID, S(1), ink);
                SelectObject(dc, pen);
                POINT eye[] = {{x-S(9),y}, {x-S(4),y-S(8)}, {x+S(4),y-S(8)}, {x+S(9),y},
                               {x+S(4),y+S(8)}, {x-S(4),y+S(8)}, {x-S(9),y}};
                PolyBezier(dc, eye, ARRAYSIZE(eye));
                SelectObject(dc, GetStockObject(DC_BRUSH));
                SetDCBrushColor(dc, ink);
                Ellipse(dc, x-S(2), y-S(2), x+S(2)+1, y+S(2)+1);
                if (!visible) { MoveToEx(dc, x-S(7), y-S(7), nullptr); LineTo(dc, x+S(7), y+S(7)); }
                RestoreDC(dc, saved);
                DeleteObject(pen);
                return TRUE;
            }
            if (item && item->CtlType == ODT_BUTTON) {
                drawButton(*item);
                return TRUE;
            }
            return FALSE;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            HWND control = reinterpret_cast<HWND>(lParam);
            int id = GetDlgCtrlID(control);
            if (id == IDC_WIFI_DLG_SSID_LABEL || id == IDC_WIFI_DLG_PASSWORD_LABEL || id == IDC_WIFI_DLG_SLOT_LABEL) {
                SetBkColor(dc, theme::kSurface);
                SetTextColor(dc, theme::kTextSecondary);
                return reinterpret_cast<LRESULT>(whiteBrush_);
            }
            if (id == IDC_WIFI_DLG_STATUS) {
                SetBkColor(dc, theme::kSurface);
                bool error = (GetWindowLongPtrW(control, GWLP_USERDATA) != 0);
                SetTextColor(dc, error ? theme::kError : theme::kTextSecondary);
                return reinterpret_cast<LRESULT>(whiteBrush_);
            }
            return reinterpret_cast<LRESULT>(colorControl(dc, control));
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            HWND control = reinterpret_cast<HWND>(lParam);
            bool enabled = IsWindowEnabled(control) != FALSE;
            SetBkColor(dc, enabled ? theme::kSurface : theme::kInputDisabled);
            SetTextColor(dc, enabled ? theme::kText : theme::kTextDisabled);
            return reinterpret_cast<LRESULT>(enabled ? whiteBrush_ : inputDisabledBrush_);
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT client{};
            GetClientRect(hwnd, &client);
            FillRect(dc, &client, whiteBrush_);
            drawCaption(hwnd, dc, fontHeading_, dpi_);
            auto field = [&](int id) {
                HWND edit = GetDlgItem(hwnd, id);
                if (!edit) return;
                RECT rc{};
                GetWindowRect(edit, &rc);
                MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&rc), 2);
                InflateRect(&rc, 1, S(4));
                rc.left = S(18); rc.right = S(342);
                bool enabled = IsWindowEnabled(edit) != FALSE;
                bool focused = enabled && GetFocus() == edit;
                FillRect(dc, &rc, enabled ? whiteBrush_ : inputDisabledBrush_);
                FrameRect(dc, &rc, focused ? accentBrush_ : enabled ? fieldBorderBrush_ : borderBrush_);
            };
            field(IDC_WIFI_DLG_SSID);
            field(IDC_WIFI_DLG_PASSWORD);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (HIWORD(lParam) < S(38)) SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        case WM_CLOSE:
            destroyWifiDialog();
            return 0;
        case WM_NCDESTROY: {
            HWND main = GetParent(hwnd);
            wifiDialog_ = nullptr;
            wifiDlgSsidLabel_ = wifiDlgSsid_ = wifiDlgPasswordLabel_ = wifiDlgPassword_ = nullptr;
            wifiDlgShow_ = wifiDlgStatus_ = wifiDlgConnect_ = wifiDlgCancel_ = nullptr;
            wifiDlgSlot_ = nullptr;
            wifiDlgConnecting_ = false;
            wifiDlgSawConnecting_ = false;
            wifiDlgExpectedSsid_.clear();
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (!exiting_ && main) {
                EnableWindow(main, TRUE);
                SetForegroundWindow(main);
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void App::wifiDialogConnect() {
    if (!wifiDialog_ || wifiDlgConnecting_ || !session_ || !session_->isOpen()) return;
    if (wifiCommandBusy_) return;
    std::wstring ssidText = controlText(wifiDlgSsid_);
    std::string ssid = wideToUtf8(wifiDlgManual_ ? trimText(ssidText) : ssidText);
    std::string password;
    if (wifiDlgManual_) {
        password = wideToUtf8(controlText(wifiDlgPassword_));
        if (ssid.empty() || ssid.size() > 32) {
            SetWindowTextW(wifiDlgStatus_, tr(L"Enter a network name of 1\u201332 bytes.", L"请输入 1–32 字节的网络名。"));
            SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 1);
            InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
            SetFocus(wifiDlgSsid_);
            return;
        }
        if (!password.empty() && (password.size() < 8 || password.size() > 64)) {
            SetWindowTextW(wifiDlgStatus_, tr(L"Use 8–64 bytes or leave blank for open Wi-Fi.", L"密码应为 8–64 字节，开放网络请留空。"));
            SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 1);
            InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
            SetFocus(wifiDlgPassword_);
            return;
        }
    } else {
        bool open = !wifiDlgPassword_;
        if (!open) password = wideToUtf8(controlText(wifiDlgPassword_));
        if (!password.empty() && (password.size() < 8 || password.size() > 64)) {
            SetWindowTextW(wifiDlgStatus_, tr(L"Password must be 8–64 bytes.", L"密码应为 8–64 字节。"));
            SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 1);
            InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
            SetFocus(wifiDlgPassword_);
            return;
        }
    }
    wifiDlgExpectedSsid_ = ssid;
    int slot = wifiDlgSlot_ ? static_cast<int>(SendMessageW(wifiDlgSlot_, CB_GETCURSEL, 0, 0))
                            : static_cast<int>(PW_PROFILE_COUNT);
    if (slot < 0 || slot >= static_cast<int>(PW_PROFILE_COUNT)) {
        SetWindowTextW(wifiDlgStatus_, tr(L"Choose a Wi-Fi slot.", L"请选择要保存的槽位。"));
        SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 1);
        InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
        SetFocus(wifiDlgSlot_);
        return;
    }
    wifiDlgConnecting_ = true;
    wifiDlgSawConnecting_ = false;
    SetWindowLongPtrW(wifiDlgStatus_, GWLP_USERDATA, 0);
    SetWindowTextW(wifiDlgStatus_, tr(L"Connecting...", L"正在连接…"));
    InvalidateRect(wifiDlgStatus_, nullptr, TRUE);
    enableWifiDialogInputs(false);
    wifiCommandBusy_ = true;
    closeBrowser();
    if (proxy_) stopProxy(L"Wi-Fi changed");
    appendLog(L"Connecting to Wi-Fi " + displaySsid(ssid) + L"...");
    auto session = session_;
    uint64_t generation = sessionGeneration_.load();
    bool requireSaved = !wifiDlgManual_ && wifiDlgPassword_ && password.empty();
    launchWorker([this, session, generation, ssid, password, requireSaved, slot]() {
        WorkResult result;
        result.kind = WorkKind::WifiConnect;
        result.generation = generation;
        result.ok = session->connectWifi(ssid, password, requireSaved, result.error, slot);
        if (!result.ok && requireSaved && result.error == wifiResultText(WifiResult::Invalid))
            result.error = tr(L"No saved password. Enter the Wi-Fi password.", L"设备中没有此网络的密码，请输入密码。");
        result.fromWifiDialog = true;
        pushResult(std::move(result));
    });
    updateUiState();
}

void App::wifiDisconnectClicked() {
    if (wifiCommandBusy_ || scanning_ || serialBusy_ || !session_ || !session_->isOpen()) return;
    wifiCommandBusy_ = true;
    updateUiState();
    closeBrowser();
    if (proxy_) stopProxy(L"Wi-Fi disconnected");
    auto session = session_;
    uint64_t generation = sessionGeneration_.load();
    launchWorker([this, session, generation]() {
        WorkResult result;
        result.kind = WorkKind::WifiDisconnect;
        result.generation = generation;
        result.ok = session->disconnectWifi(result.error);
        pushResult(std::move(result));
    });
}

void App::startListener(ProxyServer& server) {
    constexpr int timeout[] = {0,5,10,15,30,60};
    constexpr int idle[] = {0,60,120,300,600};
    session_->connectTimeout = timeout[p::value[p::ConnectTime]];
    server.onUploadQueue = [session = session_](unsigned capacity, unsigned pending) {
        session->recordUploadQueue(capacity, pending);
    };
    server.idleSeconds = idle[p::value[p::Idle]];
    server.clientLimit = p::value[p::Limit] ? 4u << p::value[p::Limit] : static_cast<unsigned>(session_->maxConnections());
    server.start();
}

void App::proxyClicked() {
    if (proxyBusy_ || serialBusy_) return;
    if (proxy_) {
        proxyOff_ = true; resumeProxy_ = false;
        stopProxy(L"Stopped");
        return;
    }
    if (!session_ || !session_->isOpen()) {
        appendLog(L"Connect to PicoWisp first.");
        return;
    }
    auto status = session_->status();
    if (!status || !status->isConnected()) {
        appendLog(L"Connect to Wi-Fi before starting the proxy.");
        return;
    }
    std::wstring address = trimText(controlText(proxyAddressEdit_));
    uint16_t port = 0;
    if (!isIPv4Address(address)) {
        appendLog(L"Invalid listen address. Use an IPv4 address such as 127.0.0.1 or 0.0.0.0.");
        groupIndex_ = p::Proxy;
        SendMessageW(group_, CB_SETCURSEL, groupIndex_, 0);
        setPage(Page::Settings);
        SetFocus(proxyAddressEdit_);
        SendMessageW(proxyAddressEdit_, EM_SETSEL, 0, -1);
        return;
    }
    if (!parsePortText(trimText(controlText(proxyPortEdit_)), port)) {
        appendLog(L"Invalid port. Enter a number from 1 to 65535.");
        groupIndex_ = p::Proxy;
        SendMessageW(group_, CB_SETCURSEL, groupIndex_, 0);
        setPage(Page::Settings);
        SetFocus(proxyPortEdit_);
        SendMessageW(proxyPortEdit_, EM_SETSEL, 0, -1);
        return;
    }

    auto proxy = std::make_unique<ProxyServer>(session_, port, [this](const std::wstring& message) { queueLog(message); }, wideToUtf8(address));
    try {
        startListener(*proxy);
        proxyOff_ = false;
        proxy_ = std::move(proxy);
        layout();
        LSTATUS settingsResult = saveProxySettings(address, port);
        if (settingsResult != ERROR_SUCCESS) appendLog(L"Could not save proxy settings (error " + std::to_wstring(settingsResult) + L").");
    } catch (const std::exception& ex) {
        proxy.reset();
        appendLog(L"Could not start proxy: " + utf8ToWide(ex.what()));
    }
    updateUiState();
}

void App::stopProxy(const std::wstring& reason) {
    if (!proxy_ || proxyBusy_) return;
    proxyBusy_ = true;
    updateUiState();
    try {
        proxy_->stop();
    } catch (const std::exception& ex) {
        appendLog(L"Could not stop proxy: " + utf8ToWide(ex.what()));
    } catch (...) {
        appendLog(L"Could not stop proxy.");
    }
    retireStats(std::move(proxy_));
    layout();
    proxyBusy_ = false;
    drainPendingLogs();
    appendLog(L"Proxy stopped (" + reason + L").");
    updateUiState();
}

bool App::canStartProxy() const {
    return !proxyBusy_ && !proxy_ && canBrowse();
}


void App::retireStats(std::unique_ptr<ProxyServer> server) {
    auto last = server->stats();
    retired_.bytesUp += last.bytesUp;
    retired_.bytesDown += last.bytesDown;
    retired_.requests += last.requests;
    updateProxyStats();
    saveTotals();
}

bool App::canBrowse() const {
    if (exiting_ || serialBusy_ || wifiCommandBusy_ || picoBusy_ || !session_ || !session_->isOpen()) return false;
    auto status = session_->status();
    return status && status->isConnected();
}

void App::closeBrowser() {
    if (browser_) browser_->close();
    if (!browserProxy_) return;
    browserProxy_->stop();
    retireStats(std::move(browserProxy_));
    updateProxyInfo();
    if (page_ == Page::Home) InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::browserClicked() {
    if (!browser_ || !canBrowse()) return;
    try {
        if (!browserProxy_) {
            // A loopback-only listener keeps browsing independent of the configured endpoint.
            auto server = std::make_unique<ProxyServer>(session_, uint16_t{0});
            server->attributeToSelf = true;
            startListener(*server);
            if (!server->port()) throw std::runtime_error("No browser proxy port");
            browserProxy_ = std::move(server);
        }
        if (browser_->open(hwnd_, L"127.0.0.1", browserProxy_->port())) {
            updateProxyInfo();
            return;
        }
    } catch (const std::exception& ex) {
        appendLog(L"Browser proxy failed: " + utf8ToWide(ex.what()));
    }
    closeBrowser();
    appendLog(L"Could not open the browser window.");
}

void App::clearNetworks() {
    if (!ListView_GetItemCount(networkView_)) return;
    networks_.clear();
    populateNetworks(false);
}

void App::populateNetworks(bool scanned) {
    populatingNetworks_ = true;
    if (networkView_) {
        ListView_DeleteAllItems(networkView_);
        for (size_t i = 0; i < networks_.size(); ++i) {
            const WifiNetwork& network = networks_[i];
            std::wstring name = displaySsid(network.ssid);
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = static_cast<int>(i);
            item.pszText = name.data();
            ListView_InsertItem(networkView_, &item);
            std::wstring rssi = std::to_wstring(network.rssi) + L" dBm";
            std::wstring type = networkSecurity(network);
            ListView_SetItemText(networkView_, static_cast<int>(i), 1, rssi.data());
            ListView_SetItemText(networkView_, static_cast<int>(i), 2, type.data());
        }
        if (scanned) {
            LVITEMW manual{};
            manual.mask = LVIF_TEXT;
            manual.iItem = static_cast<int>(networks_.size());
            manual.pszText = const_cast<wchar_t*>(tr(L"Other network", L"其他网络"));
            ListView_InsertItem(networkView_, &manual);
        }
    }
    populatingNetworks_ = false;
    layout();
}

void App::networkClicked(int index) {
    if (index < 0 || static_cast<size_t>(index) > networks_.size()) return;
    if (!session_ || !session_->isOpen() || wifiCommandBusy_ || scanning_ || serialBusy_) return;
    auto status = session_->status();
    if (status && status->state == WifiState::Connecting) return;
    if (static_cast<size_t>(index) == networks_.size()) {
        createWifiDialog(L"", true, false);
        return;
    }
    const WifiNetwork& network = networks_[static_cast<size_t>(index)];
    createWifiDialog(displaySsid(network.ssid), false, network.authMode == 0, network.saved);
}

LRESULT App::handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreatedMessage_ != 0 && message == taskbarCreatedMessage_) {
        trayAdded_ = false;
        addTrayIcon();
        updateTrayIcon();
        return 0;
    }
    switch (message) {
        case WM_DPICHANGED: {
            if (popup_) SendMessageW(popup_, WM_CLOSE, 0, 0);
            scaleFonts(HIWORD(wParam));
            const auto& r = *reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd_, nullptr, r.left, r.top, mini_ ? S(miniWidth) : r.right - r.left,
                         mini_ ? S(miniHeight) : r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (!p::value[p::Theme] && documents_) refreshTheme();
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_CREATE:
            scaleFonts(GetDpiForWindow(hwnd_));
            createControls();
            layout();
            return 0;
        case WM_SIZE:
            layout();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT &&
                (reinterpret_cast<HWND>(wParam) == proxyStatsLabel_ ||
                 reinterpret_cast<HWND>(wParam) == trafficStatsLabel_)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mini_) {
                info->ptMaxTrackSize = info->ptMinTrackSize = POINT{S(miniWidth), S(miniHeight)};
                return 0;
            }
            RECT minimum{0, 0, S(510), S(kMinClientHeight)};
            AdjustWindowRectExForDpi(&minimum, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, FALSE, 0, static_cast<UINT>(dpi_));
            info->ptMinTrackSize.x = minimum.right - minimum.left;
            info->ptMinTrackSize.y = minimum.bottom - minimum.top;
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (mini_) {
                POINT pt{};
                GetCursorPos(&pt);
                if (DragDetect(hwnd_, pt)) SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, GetMessagePos());
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_LBUTTONDBLCLK:
            if (mini_) { toggleMini(); return 0; }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_CONTEXTMENU:
            if (mini_) { showTrayMenu(); return 0; }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_CTLCOLORSTATIC:
            return reinterpret_cast<LRESULT>(colorControl(reinterpret_cast<HDC>(wParam), reinterpret_cast<HWND>(lParam)));
        case WM_CTLCOLOREDIT: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            HWND control = reinterpret_cast<HWND>(lParam);
            bool enabled = IsWindowEnabled(control) != FALSE;
            SetBkColor(dc, enabled ? theme::kSurface : theme::kInputDisabled);
            SetTextColor(dc, enabled ? theme::kText : theme::kTextDisabled);
            return reinterpret_cast<LRESULT>(enabled ? whiteBrush_ : inputDisabledBrush_);
        }
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetBkColor(dc, theme::kSurface);
            SetTextColor(dc, theme::kText);
            return reinterpret_cast<LRESULT>(whiteBrush_);
        }
        case WM_DRAWITEM: {
            auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (item->CtlType == ODT_BUTTON) drawButton(*item);
            else if (item->CtlType == ODT_LISTVIEW) drawNetworkItem(*item);
            else if (item->CtlType == ODT_COMBOBOX) {
                bool selected = item->itemState & ODS_SELECTED;
                bool disabled = item->itemState & ODS_DISABLED;
                HDC dc = item->hDC;
                int saved = SaveDC(dc);
                SetDCBrushColor(dc, disabled ? theme::kInputDisabled : selected ? theme::kSecondaryHover : theme::kSurface);
                FillRect(dc, &item->rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                if (item->itemID != UINT_MAX) {
                    auto len = SendMessageW(item->hwndItem, CB_GETLBTEXTLEN, item->itemID, 0);
                    if (len > 0) {
                        std::wstring text(len + 1, L'\0');
                        SendMessageW(item->hwndItem, CB_GETLBTEXT, item->itemID, reinterpret_cast<LPARAM>(text.data()));
                        SelectObject(dc, item->hwndItem == group_ ? fontHeading_ : fontBody_);
                        SetTextColor(dc, disabled ? theme::kTextDisabled : theme::kText);
                        SetBkMode(dc, TRANSPARENT);
                        RECT r = item->rcItem;
                        r.left += S(4);
                        DrawTextW(dc, text.c_str(), -1, &r, DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                    }
                }
                RestoreDC(dc, saved);
            }
            return TRUE;
        }
        case WM_MEASUREITEM: {
            auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
            if (measure->CtlType == ODT_COMBOBOX) {
                measure->itemHeight = S(22);
                return TRUE;
            }
            if (measure->CtlType == ODT_LISTVIEW) {
                measure->itemHeight = static_cast<UINT>(S(kNetworkRowHeight));
                return TRUE;
            }
            return FALSE;
        }
        case WM_TIMER:
            if (wParam == kTrayCheckTimerId && !exiting_) {
                if (trayAdded_) updateTrayIcon();
                else addTrayIcon();
                return 0;
            }
            if (wParam == kStatsTimerId) {
                if (wakeDeadline_ && GetTickCount64() >= wakeDeadline_ && !serialBusy_ && session_ && !exiting_) {
                    if (p::value[p::RetryUsb] && !manualOff_) {
                        dropSession(tr(L"No reply after resume", L"唤醒后设备未响应"));
                    }
                    wakeDeadline_ = 0;
                }
                if (page_ == Page::Settings && groupIndex_ == p::Device) refreshProfiles();
                probeWifiStatus();
                saveSamples();
                updateProxyStats();
                if (details_ && details_->visible()) updateDetails();
                updateConnections();
                if (!wifiConnected_) attempted_ = false;
                if (wifiConnected_ && !attempted_ && !proxyOff_ && !picoBusy_ && !wifiCommandBusy_ &&
                    (resumeProxy_ || p::value[p::AutoProxy]) && canStartProxy()) {
                    attempted_ = true;
                    resumeProxy_ = false;
                    proxyClicked();
                }
            } else if (wParam == kReconnectTimerId) {
                KillTimer(hwnd_, kReconnectTimerId);
                if (p::value[p::RetryUsb] && !session_ && !manualOff_) { refreshPorts(); autoConnect(); }
            }
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC && !exiting_ && !manualOff_ && !serialBusy_) {
                // After resume, the serial handle may still be present even though the device has rebooted.
                // Probe first and keep healthy sessions.
                if (session_) {
                    lastProbeMs_ = GetTickCount64();
                    wakeDeadline_ = lastProbeMs_ + 10000;
                    launchWorker([session = session_] { session->requestStatus(); });
                } else if (usbLost_ && p::value[p::RetryUsb]) {
                    SetTimer(hwnd_, kReconnectTimerId, 500, nullptr);
                }
            }
            return TRUE;
        case WM_DEVICECHANGE:
            if (wParam == DBT_DEVNODES_CHANGED || wParam == DBT_DEVICEARRIVAL ||
                wParam == DBT_DEVICEREMOVECOMPLETE) {
                refreshPorts();
                // Refreshing sets the normal retry interval. When the device arrives, prefer a short delay.
                if (wParam != DBT_DEVICEREMOVECOMPLETE && !session_ && p::value[p::RetryUsb] && !manualOff_)
                    SetTimer(hwnd_, kReconnectTimerId, 500, nullptr);
            }
            return TRUE;
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            UINT code = HIWORD(wParam);
            if (id == IDC_GROUP && code == CBN_SELCHANGE) {
                groupIndex_ = static_cast<int>(SendMessageW(group_, CB_GETCURSEL, 0, 0));
                setPage(Page::Settings);
                return 0;
            }
            if (id >= IDC_PREF && id < IDC_PREF + static_cast<int>(p::Count)) {
                int i = id - IDC_PREF;
                auto items = p::options[i].choices;
                if (items && !*items && (code == EN_SETFOCUS || code == EN_KILLFOCUS))
                    InvalidateRect(hwnd_, &preferenceEditRect_, FALSE);
                if (code == static_cast<UINT>(!items ? BN_CLICKED : *items ? CBN_SELCHANGE : EN_KILLFOCUS)) changePref(i);
                return 0;
            }
            if (id == IDC_ACTION && code == BN_CLICKED && groupIndex_ == p::Activity) {
                SetWindowTextW(logEdit_, L"");
                return 0;
            }
            if (groupIndex_ == p::Browser && code == BN_CLICKED &&
                (id == IDC_CLEAR_HISTORY || id == IDC_CLEAR_CACHE || id == IDC_ACTION)) {
                if (!browser_->isOpen()) {
                    prompt(hwnd_, tr(L"Open the browser first.", L"请先打开浏览器。"), L"PicoWisp", MB_OK);
                    return 0;
                }
                using Data = BrowserWindow::Data;
                auto kind = id == IDC_CLEAR_HISTORY ? Data::History : id == IDC_CLEAR_CACHE ? Data::Cache : Data::All;
                const auto* question = kind == Data::History ?
                    tr(L"Clear browsing history and address suggestions?", L"清除浏览历史记录和地址栏补全记录？") :
                    kind == Data::Cache ? tr(L"Clear cached files and website caches?", L"清除缓存文件和网站缓存？") :
                    tr(L"Clear all data for the open browser profile, including cookies and saved passwords?",
                       L"清除当前浏览器配置的全部数据，包括 Cookie 和已保存的密码？");
                if (prompt(hwnd_, question, L"PicoWisp", MB_YESNO | MB_DEFBUTTON2) == IDYES)
                    browser_->clearData(kind);
                return 0;
            }
            if (id == IDC_RESET && code == BN_CLICKED && groupIndex_ != p::Device) {
                if (prompt(hwnd_,tr(L"Restore defaults for this section?",L"恢复本组默认设置？"),L"PicoWisp",MB_YESNO|MB_DEFBUTTON2)!=IDYES) return 0;
                for (int i = 0; i < p::Count; ++i) {
                    auto& o = p::options[i];
                    if (groupIndex_ != o.group || i == p::Lan) continue;
                    if (i == p::Preferred || i == p::HomeUrl) SetWindowTextW(pref_[i], i == p::Preferred ? L"" : p::kBlankPage);
                    else SendMessageW(pref_[i], o.choices ? CB_SETCURSEL : BM_SETCHECK, o.initial, 0);
                    changePref(i);
                }
                if (groupIndex_ == p::Proxy) {
                    SetWindowTextW(proxyAddressEdit_, kDefaultProxyAddress);
                    SetWindowTextW(proxyPortEdit_, std::to_wstring(kDefaultProxyPort).c_str());
                    saveEndpoint();
                }
                if (groupIndex_ == p::General && isAutoStartEnabled()) SendMessageW(autoStartCheck_, BM_CLICK, 0, 0);
                return 0;
            }
            if ((id == IDC_PROXY_ADDRESS || id == IDC_PROXY_PORT) && code == EN_KILLFOCUS) saveEndpoint();
            if (id == IDC_PORT_COMBO && code == CBN_SELCHANGE) {
                updateUiState();
                return 0;
            }

            if (isInputControl(id) && (code == EN_SETFOCUS || code == EN_KILLFOCUS)) {
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (id >= IDC_PICO_FIELD && id < IDC_PICO_FIELD + static_cast<int>(FieldCount) &&
                (code == EN_CHANGE || code == CBN_SELCHANGE || code == BN_CLICKED)) {
                if (id == IDC_PICO_FIELD + static_cast<int>(Profile)) SendMessageW(inputs_[Forget], BM_SETCHECK, BST_UNCHECKED, 0);
                picoMessage_.clear();
                picoMessageColor_ = theme::kTextSecondary;
                SetWindowTextW(picoMessageLabel_, L"");
                return 0;
            }
            if (id == IDC_PROXY_STATS) {
                updateConnections();
                if (connections_) connections_->show(hwnd_);
                return 0;
            }
            if (id == IDC_TRAFFIC_STATS) {
                updateDetails();
                details_->show(hwnd_);
                return 0;
            }
            if (code != BN_CLICKED) return 0;
            if (id == IDC_TAB_HOME) setPage(Page::Home);
            else if (id == IDC_TAB_SETTINGS) setPage(Page::Settings);
            else if (id == IDC_MENU) showTrayMenu(menuButton_);
            else if (id == IDC_REFRESH) refreshPorts();
            else if (id == IDC_CONNECT) connectClicked();

            else if (id == IDC_SCAN) scanClicked();
            else if (id == IDC_WIFI_DISCONNECT) wifiDisconnectClicked();
            else if (id == IDC_AUTOSTART) {
                bool wanted = SendMessageW(autoStartCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
                LSTATUS status = setAutoStart(wanted);
                if (status != ERROR_SUCCESS) {
                    SendMessageW(autoStartCheck_, BM_SETCHECK, wanted ? BST_UNCHECKED : BST_CHECKED, 0);
                    appendLog(L"Could not update Start with Windows (error " + std::to_wstring(status) + L").");
                } else {
                    appendLog(wanted ? L"Start with Windows enabled." : L"Start with Windows disabled.");
                }
            } else if (id == IDC_BACKUP || id == IDC_RESTORE) {
                transferSettings(id == IDC_RESTORE);
            } else if (id == IDC_PICO_SAVE) {
                savePicoSettings();
            }
            return 0;
        }
        case WM_NOTIFY: {
            auto* header = reinterpret_cast<NMHDR*>(lParam);
            if (header->idFrom == IDC_NETWORKS && header->hwndFrom == networkView_) {
                if ((header->code == NM_CLICK || header->code == NM_RETURN) && !populatingNetworks_) {
                    int index = -1;
                    if (header->code == NM_CLICK) {
                        auto* activate = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                        index = activate->iItem;
                    } else {
                        index = ListView_GetNextItem(networkView_, -1, LVNI_SELECTED);
                    }
                    networkClicked(index);
                }
            }
            return 0;
        }
        case BrowserWindow::ClearedMessage:
            prompt(hwnd_, wParam ? tr(L"Browser data cleared.",L"浏览数据已清除。") :
                   tr(L"Could not clear browser data.",L"无法清除浏览数据。"), L"PicoWisp", MB_OK);
            return 0;
        case BrowserWindow::ClosedMessage:
            if (browserProxy_ && !browser_->isOpen()) closeBrowser();
            return 0;
        case WM_APP_LOG:
            drainPendingLogs();
            return 0;
        case WM_APP_STATUS:
            if (!exiting_ && static_cast<uint64_t>(wParam) == sessionGeneration_.load()) {
                auto status = session_ ? session_->status() : std::nullopt;
                // RSSI changes alone are shown in Network details, not on Home.
                bool changed = renderedStatus_.has_value() != status.has_value();
                if (status && renderedStatus_) {
                    changed = status->state != renderedStatus_->state || status->error != renderedStatus_->error ||
                              status->ssid != renderedStatus_->ssid || status->ip != renderedStatus_->ip;
                }
                bool wasStale = statusStale_;
                renderedStatus_ = status;
                wakeDeadline_ = 0;
                lastStatusMs_ = GetTickCount64();
                statusStale_ = false;
                if (proxy_ || browserProxy_) {
                    if (!status || !status->isConnected()) {
                        closeBrowser();
                        if (proxy_) resumeProxy_ = p::value[p::Restore] != 0;
                        attempted_ = false;
                        stopProxy(L"Wi-Fi disconnected");
                    }
                }
                if (changed || wasStale) updateUiState();
            }
            return 0;
        case WM_APP_WORK:
            processResults();
            return 0;
        case WM_APP_DROPDOWN: {
            HWND box = reinterpret_cast<HWND>(wParam);
            if (IsChild(hwnd_, box) && IsWindowEnabled(box)) showTrayMenu(box, true);
            return 0;
        }
        case WM_APP_MENU:
            if (!exiting_) onTrayCommand(static_cast<UINT>(wParam));
            return 0;
        case WM_APP_LOST:
            processLost();
            return 0;
        case kTrayCallbackMessage:
            onTrayMessage(lParam);
            return 0;
        case WM_CLOSE:
            if (exiting_) return 0;
            if (p::value[p::CloseTray]) hideToTray(); else requestExit();
            return 0;
        case WM_QUERYENDSESSION: return TRUE;
        case WM_ENDSESSION:
            if (wParam) requestExit();
            return 0;
        case WM_DESTROY:
            removeTrayIcon();
            hwnd_ = nullptr;
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&controls);
    HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = 0;
    {
        App app(instance);
        if (!app.create(showCommand)) result = 1;
        else result = app.run();
    }
    if (SUCCEEDED(comResult)) CoUninitialize();
    return result;
}
