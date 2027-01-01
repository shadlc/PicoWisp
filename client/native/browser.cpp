#include "browser.h"
#include "address_history.h"
#include <wrl/event.h>

#include <objbase.h>
#include <commctrl.h>
#include <wrl/client.h>
#include <WebView2.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <functional>
#include <iterator>
#include <string>
#include <utility>

#include "resource.h"
#include "ui_theme.h"
#include "preferences.h"
namespace p = prefs;

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kBrowserClass[] = L"PicoWispBrowserWindow";
constexpr wchar_t kHostClass[] = L"PicoWispBrowserHost";

const wchar_t* windowTitle() { return p::tr(L"Browser", L"浏览器"); }
constexpr UINT_PTR kAddressSubclassId = 1;

enum ControlId : int {
    IDC_BACK = 201,
    IDC_FORWARD = 202,
    IDC_RELOAD = 203,
    IDC_ADDRESS = 204,
    IDC_STATUS = 206,
};

template <typename Derived, typename Interface>
class ComHandler : public Interface {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Interface)) {
            *object = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG previous = refs_.fetch_sub(1);
        if (previous == 1) {
            delete static_cast<Derived*>(this);
            return 0;
        }
        return previous - 1;
    }

private:
    // Each handler is constructed directly into a ComPtr, which takes the first reference.
    std::atomic<ULONG> refs_{0};
};

using EnvironmentCallback = std::function<void(HRESULT, ICoreWebView2Environment*)>;
using ControllerCallback = std::function<void(HRESULT, ICoreWebView2Controller*)>;
using SenderCallback = std::function<void(ICoreWebView2*)>;
using NavigationCallback =
    std::function<void(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*)>;

class EnvironmentCompletedHandler final
    : public ComHandler<EnvironmentCompletedHandler,
                        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> {
public:
    explicit EnvironmentCompletedHandler(EnvironmentCallback callback) : callback_(std::move(callback)) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Environment* result) override {
        callback_(errorCode, result);
        return S_OK;
    }

private:
    EnvironmentCallback callback_;
};

class ControllerCompletedHandler final
    : public ComHandler<ControllerCompletedHandler,
                        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler> {
public:
    explicit ControllerCompletedHandler(ControllerCallback callback) : callback_(std::move(callback)) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* result) override {
        callback_(errorCode, result);
        return S_OK;
    }

private:
    ControllerCallback callback_;
};

class SourceChangedHandler final
    : public ComHandler<SourceChangedHandler, ICoreWebView2SourceChangedEventHandler> {
public:
    explicit SourceChangedHandler(SenderCallback callback) : callback_(std::move(callback)) {}
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) override {
        callback_(sender);
        return S_OK;
    }

private:
    SenderCallback callback_;
};

class HistoryChangedHandler final
    : public ComHandler<HistoryChangedHandler, ICoreWebView2HistoryChangedEventHandler> {
public:
    explicit HistoryChangedHandler(SenderCallback callback) : callback_(std::move(callback)) {}
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, IUnknown*) override {
        callback_(sender);
        return S_OK;
    }

private:
    SenderCallback callback_;
};

class TitleChangedHandler final
    : public ComHandler<TitleChangedHandler, ICoreWebView2DocumentTitleChangedEventHandler> {
public:
    explicit TitleChangedHandler(SenderCallback callback) : callback_(std::move(callback)) {}
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, IUnknown*) override {
        callback_(sender);
        return S_OK;
    }

private:
    SenderCallback callback_;
};

class NavigationCompletedHandler final
    : public ComHandler<NavigationCompletedHandler, ICoreWebView2NavigationCompletedEventHandler> {
public:
    explicit NavigationCompletedHandler(NavigationCallback callback) : callback_(std::move(callback)) {}
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender,
                                     ICoreWebView2NavigationCompletedEventArgs* args) override {
        callback_(sender, args);
        return S_OK;
    }

private:
    NavigationCallback callback_;
};

std::wstring hresultText(HRESULT hr) {
    wchar_t buffer[16]{};
    std::swprintf(buffer, std::size(buffer), L"0x%08X", static_cast<unsigned>(hr));
    return buffer;
}

std::wstring navigationErrorText(COREWEBVIEW2_WEB_ERROR_STATUS status) {
    switch (status) {
        case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED:
            return p::tr(L"host not found", L"找不到主机");
        case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT:
            return p::tr(L"cannot connect (check the proxy and device)", L"无法连接，请检查代理和设备");
        case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT:
            return p::tr(L"connection timed out", L"连接超时");
        case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE:
            return p::tr(L"server unreachable", L"无法访问服务器");
        case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED:
            return p::tr(L"connection aborted", L"连接已中止");
        case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET:
            return p::tr(L"connection reset", L"连接已重置");
        case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED:
            return p::tr(L"network disconnected", L"网络已断开");
        case COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED:
            return p::tr(L"navigation canceled", L"已取消导航");
        case COREWEBVIEW2_WEB_ERROR_STATUS_ERROR_HTTP_INVALID_SERVER_RESPONSE:
            return p::tr(L"invalid HTTP response", L"HTTP 响应无效");
        case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT:
        case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
        case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
        case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
            return p::tr(L"certificate error", L"证书错误");
        default:
            return p::tr(L"error ", L"错误 ") + std::to_wstring(static_cast<int>(status));
    }
}

std::wstring userDataFolder() {
    return p::root + L"\\WebView2";
}

class ClearHandler final : public ComHandler<ClearHandler, ICoreWebView2ClearBrowsingDataCompletedHandler> {
    HWND owner_;
    bool cleared_;
public:
    ClearHandler(HWND owner, bool cleared) : owner_(owner), cleared_(cleared) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result) override {
        if (owner_) PostMessageW(owner_, BrowserWindow::ClearedMessage, cleared_ && SUCCEEDED(result), 0);
        return S_OK;
    }
};

std::wstring controlText(HWND control) {
    int length = GetWindowTextLengthW(control);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    int copied = GetWindowTextW(control, text.data(), length + 1);
    text.resize(static_cast<size_t>(std::max(copied, 0)));
    return text;
}

std::wstring trim(const std::wstring& text) {
    size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

bool hasPrefixIgnoreCase(const std::wstring& text, const wchar_t* prefix) {
    size_t length = std::wcslen(prefix);
    return text.size() >= length && _wcsnicmp(text.c_str(), prefix, length) == 0;
}

}  // namespace

struct BrowserWindow::Impl : std::enable_shared_from_this<BrowserWindow::Impl> {
    static constexpr UINT kPopupClosed = WM_APP + 1;

    Impl(HINSTANCE instance, Log log, Impl* parent = nullptr)
        : instance_(instance), log_(std::move(log)), parent_(parent) {
        setDpi(GetDpiForSystem());
        refreshTheme();
        if (parent_) return;
        wc_.cbSize = sizeof(wc_);
        wc_.lpfnWndProc = &Impl::windowProc;
        wc_.hInstance = instance_;
        wc_.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc_.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON));
        wc_.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        wc_.lpszClassName = kBrowserClass;
        registered_ = RegisterClassExW(&wc_) != 0;

        WNDCLASSEXW host{};
        host.cbSize = sizeof(host);
        host.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
            if (msg == WM_ERASEBKGND) {
                RECT client{};
                GetClientRect(hwnd, &client);
                auto dc = reinterpret_cast<HDC>(wp);
                SetDCBrushColor(dc, pw::theme::kSurface);
                FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                return 1;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        };
        host.hInstance = instance_;
        host.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        host.lpszClassName = kHostClass;
        hostRegistered_ = RegisterClassExW(&host) != 0;
    }

    ~Impl() {
        close();
        if (registered_) UnregisterClassW(kBrowserClass, instance_);
        if (hostRegistered_) UnregisterClassW(kHostClass, instance_);
        for (HFONT* font : {&fontBody_, &fontSmall_, &fontIcon_}) {
            if (*font) DeleteObject(*font);
            *font = nullptr;
        }
        for (HBRUSH* brush : {&whiteBrush_, &toolbarBrush_, &dividerBrush_, 
                              &disabledBrush_, &errorBrush_}) {
            if (*brush) DeleteObject(*brush);
            *brush = nullptr;
        }
    }

    int S(int value) const { return static_cast<int>(value * scale_ + 0.5); }

    void setDpi(UINT dpi) {
        if (!dpi) dpi = 96;
        if (dpi_ == static_cast<int>(dpi) && fontBody_ && fontSmall_ && fontIcon_) return;
        dpi_ = static_cast<int>(dpi);
        scale_ = static_cast<double>(dpi_) / 96.0;

        HFONT body = pw::theme::createFont(dpi, 93, FW_NORMAL);
        HFONT smallFont = pw::theme::createFont(dpi, 90, FW_NORMAL);
        HFONT icon = pw::theme::createFont(dpi, 98, FW_NORMAL, L"Segoe MDL2 Assets");
        HFONT oldBody = fontBody_;
        HFONT oldSmall = fontSmall_;
        HFONT oldIcon = fontIcon_;
        fontBody_ = body;
        fontSmall_ = smallFont;
        fontIcon_ = icon;

        if (addressEdit_) SendMessageW(addressEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
        if (statusLabel_) SendMessageW(statusLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
        for (HWND button : {backButton_, forwardButton_, reloadButton_}) {
            if (button) SendMessageW(button, WM_SETFONT, reinterpret_cast<WPARAM>(fontIcon_), TRUE);
        }
        if (tooltip_) SendMessageW(tooltip_, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);

        if (oldBody) DeleteObject(oldBody);
        if (oldSmall) DeleteObject(oldSmall);
        if (oldIcon) DeleteObject(oldIcon);
    }

    bool open(HWND owner, const std::wstring& proxyHost, uint16_t proxyPort) {
        if (hwnd_) {
            if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            return true;
        }
        if (!parent_) {
            if (!registered_ || !hostRegistered_) return false;
            ephemeral_ = p::value[p::Private] || p::value[p::ClearExit];
            history_.open(ephemeral_ ? L"" : p::root + L"\\AddressHistory.txt");
        } else {
            ephemeral_ = parent_->ephemeral_;
        }
        owner_ = owner;
        proxyHost_ = proxyHost;
        proxyPort_ = proxyPort;
        setDpi(GetDpiForWindow(owner));
        DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        RECT frame{0, 0, S(840), S(560)};
        if (p::value[p::BrowserSize]) {
            frame.right = p::number(L"BrowserWidth", frame.right, S(320), GetSystemMetrics(SM_CXVIRTUALSCREEN));
            frame.bottom = p::number(L"BrowserHeight", frame.bottom, S(180), GetSystemMetrics(SM_CYVIRTUALSCREEN));
        }
        AdjustWindowRectExForDpi(&frame, style, FALSE, 0, static_cast<UINT>(dpi_));
        int width = frame.right - frame.left;
        int height = frame.bottom - frame.top;
        MONITORINFO monitor{sizeof(monitor)};
        bool haveMonitor = GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor) != FALSE;
        int x = 0;
        int y = 0;
        RECT ownerRect{};
        if (IsWindowVisible(owner) && !IsIconic(owner) && GetWindowRect(owner, &ownerRect)) {
            x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
            y = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - height) / 2;
        } else if (haveMonitor) {
            x = monitor.rcWork.left + ((monitor.rcWork.right - monitor.rcWork.left) - width) / 2;
            y = monitor.rcWork.top + ((monitor.rcWork.bottom - monitor.rcWork.top) - height) / 2;
        }
        if (haveMonitor) {
            width = std::min<int>(width, monitor.rcWork.right - monitor.rcWork.left);
            height = std::min<int>(height, monitor.rcWork.bottom - monitor.rcWork.top);
            x = std::max<int>(monitor.rcWork.left, std::min<int>(x, monitor.rcWork.right - width));
            y = std::max<int>(monitor.rcWork.top, std::min<int>(y, monitor.rcWork.bottom - height));
        }
        hwnd_ = CreateWindowExW(0, kBrowserClass, windowTitle(), style, x, y, width, height, owner,
                                nullptr, instance_, this);
        if (!hwnd_) {
            owner_ = nullptr;
            return false;
        }
        pw::theme::titleBar(hwnd_);
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        UpdateWindow(hwnd_);
        SetForegroundWindow(hwnd_);
        if (parent_) onEnvironment(++generation_, S_OK, parent_->environment_.Get());
        else initWebView();
        return true;
    }

    void close() {
        if (hwnd_) DestroyWindow(hwnd_);
    }

    bool isOpen() const { return hwnd_ != nullptr; }

    void refreshLanguage() {
        if (!hwnd_) return;
        if (webview_) updateTitle(webview_.Get());
        else SetWindowTextW(hwnd_, windowTitle());
        setTooltips(TTM_UPDATETIPTEXTW);
        for (auto& popup : popups_) popup->refreshLanguage();
    }

    void refreshTheme() {
        pw::theme::replaceBrush(whiteBrush_, pw::theme::kSurface);
        pw::theme::replaceBrush(toolbarBrush_, pw::theme::kPage);
        pw::theme::replaceBrush(dividerBrush_, pw::theme::kDivider);
        pw::theme::replaceBrush(disabledBrush_, pw::theme::kInputDisabled);
        pw::theme::replaceBrush(errorBrush_, pw::theme::kErrorBackground);
        if (!hwnd_) return;
        pw::theme::titleBar(hwnd_);
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
        for (auto& popup : popups_) popup->refreshTheme();
    }

    void setTooltips(UINT message) {
        if (!tooltip_) return;
        auto updateTip = [this, message](HWND control, const wchar_t* text) {
            TOOLINFOW info{};
            info.cbSize = sizeof(info);
            info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
            info.hwnd = hwnd_;
            info.uId = reinterpret_cast<UINT_PTR>(control);
            info.lpszText = const_cast<wchar_t*>(text);
            SendMessageW(tooltip_, message, 0, reinterpret_cast<LPARAM>(&info));
        };
        updateTip(backButton_, p::tr(L"Back", L"后退"));
        updateTip(forwardButton_, p::tr(L"Forward", L"前进"));
        updateTip(reloadButton_, p::tr(L"Reload", L"刷新"));
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        Impl* impl = nullptr;
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            impl = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl));
            impl->hwnd_ = hwnd;
        } else {
            impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (message == WM_NCDESTROY) {
            LRESULT result = DefWindowProcW(hwnd, message, wParam, lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (impl) impl->hwnd_ = nullptr;
            return result;
        }
        if (impl) return impl->handleMessage(hwnd, message, wParam, lParam);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    static LRESULT CALLBACK addressProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR id, DWORD_PTR ref) {
        auto* impl = reinterpret_cast<Impl*>(ref);
        if (message == WM_CHAR && wParam == 1) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        if (message == WM_KEYDOWN && wParam == VK_ESCAPE && impl && impl->webview_) {
            impl->syncAddress(impl->webview_.Get());
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        if (message == WM_KEYDOWN && wParam == VK_RETURN) {
            if (impl) impl->navigateFromAddress();
            return 0;
        }
        if (message == WM_CHAR && wParam >= 32 && impl && !impl->ephemeral_) {
            auto result = DefSubclassProc(hwnd, message, wParam, lParam);
            impl->completeAddress();
            return result;
        }
        if (message == WM_CHAR && (wParam == L'\r' || wParam == VK_ESCAPE)) return 0;
        if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, &Impl::addressProc, id);
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }

    LRESULT handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                setDpi(GetDpiForWindow(hwnd));
                return createControls() ? 0 : -1;
            case WM_DPICHANGED: {
                setDpi(HIWORD(wParam));
                auto* suggested = reinterpret_cast<const RECT*>(lParam);
                if (suggested) {
                    SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                                 suggested->right - suggested->left, suggested->bottom - suggested->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                layout();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_SIZE:
                layout();
                return 0;
            case WM_LBUTTONDOWN: {
                POINT pt{LOWORD(lParam), HIWORD(lParam)};
                if (PtInRect(&addressRect_, pt) && IsWindowEnabled(addressEdit_)) {
                    SetFocus(addressEdit_);
                    SendMessageW(addressEdit_, EM_SETSEL, 0, -1);
                    return 0;
                }
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            case WM_GETMINMAXINFO: {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                info->ptMinTrackSize.x = S(560);
                info->ptMinTrackSize.y = S(380);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
                paint();
                return 0;
            case WM_ACTIVATE:
                if (LOWORD(wParam) == WA_INACTIVE) InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            case WM_CTLCOLORSTATIC: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                HWND control = reinterpret_cast<HWND>(lParam);
                if (control == addressEdit_) {
                    SetBkColor(dc, pw::theme::kInputDisabled);
                    SetTextColor(dc, pw::theme::kTextDisabled);
                    return reinterpret_cast<LRESULT>(disabledBrush_);
                }
                bool error = statusError_;
                SetBkColor(dc, error ? pw::theme::kErrorBackground : pw::theme::kPage);
                SetTextColor(dc, error ? pw::theme::kError : pw::theme::kTextSecondary);
                return reinterpret_cast<LRESULT>(error ? errorBrush_ : toolbarBrush_);
            }
            case WM_CTLCOLOREDIT: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkColor(dc, pw::theme::kSurface);
                SetTextColor(dc, pw::theme::kText);
                return reinterpret_cast<LRESULT>(whiteBrush_);
            }
            case WM_CTLCOLORBTN: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkColor(dc, pw::theme::kPage);
                return reinterpret_cast<LRESULT>(toolbarBrush_);
            }
            case WM_DRAWITEM: {
                auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                if (item->CtlType == ODT_BUTTON) {
                    drawIconButton(*item);
                    return TRUE;
                }
                return FALSE;
            }
            case WM_COMMAND: {
                int id = LOWORD(wParam);
                UINT code = HIWORD(wParam);
                if (id == IDC_ADDRESS && code == EN_CHANGE) suggestedUrl_.clear();
                if (id == IDC_ADDRESS && (code == EN_SETFOCUS || code == EN_KILLFOCUS)) {
                    InvalidateRect(hwnd_, &addressRect_, FALSE);
                    return 0;
                }
                if (code != BN_CLICKED) return 0;
                switch (id) {
                    case IDC_BACK:
                        if (webview_) webview_->GoBack();
                        break;
                    case IDC_FORWARD:
                        if (webview_) webview_->GoForward();
                        break;
                    case IDC_RELOAD:
                        if (webview_) webview_->Reload();
                        break;
                    default:
                        break;
                }
                return 0;
            }
            case kPopupClosed:
                std::erase_if(popups_, [](const auto& popup) { return !popup->isOpen(); });
                return 0;
            case WM_CLOSE:
                DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY:
                if (!parent_ && p::value[p::BrowserSize] && !IsZoomed(hwnd) && !IsIconic(hwnd)) {
                    RECT r{}; GetClientRect(hwnd, &r);
                    p::write(L"BrowserWidth", std::to_wstring(r.right));
                    p::write(L"BrowserHeight", std::to_wstring(r.bottom));
                }
                for (auto& popup : popups_) popup->close();
                popups_.clear();
                releaseWebView();
                suggestedUrl_.clear();
                if (tooltip_) DestroyWindow(tooltip_);
                tooltip_ = nullptr;
                hwnd_ = nullptr;
                webHost_ = nullptr;
                backButton_ = nullptr;
                forwardButton_ = nullptr;
                reloadButton_ = nullptr;
                addressEdit_ = nullptr;
                statusLabel_ = nullptr;
                if (owner_) PostMessageW(owner_, parent_ ? kPopupClosed : BrowserWindow::ClosedMessage, 0, 0);
                owner_ = nullptr;
                return 0;
            default:
                return DefWindowProcW(hwnd, message, wParam, lParam);
        }
    }

    bool createControls() {
        auto makeButton = [this](const wchar_t* glyph, int id) {
            HWND control = CreateWindowExW(0, L"BUTTON", glyph,
                                           WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, 0, 0,
                                           10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                           instance_, nullptr);
            if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(fontIcon_), TRUE);
            return control;
        };
        backButton_ = makeButton(L"\uE72B", IDC_BACK);
        forwardButton_ = makeButton(L"\uE72A", IDC_FORWARD);
        reloadButton_ = makeButton(L"\uE72C", IDC_RELOAD);
        addressEdit_ = CreateWindowExW(0, L"EDIT", parent_ ? L"" : p::homepage.c_str(),
                                       WS_CHILD | WS_VISIBLE | ES_LEFT | ES_AUTOHSCROLL | WS_TABSTOP, 0,
                                       0, 10, 10, hwnd_,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ADDRESS)),
                                       instance_, nullptr);
        statusLabel_ = CreateWindowExW(0, L"STATIC", L"",
                                       WS_CHILD | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
                                       0, 0, 10, 10, hwnd_,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS)),
                                       instance_, nullptr);
        webHost_ = CreateWindowExW(0, kHostClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0,
                                   10, 10, hwnd_, nullptr, instance_, nullptr);
        if (!backButton_ || !forwardButton_ || !reloadButton_ || !addressEdit_ || !statusLabel_ || !webHost_) {
            return false;
        }
        SendMessageW(addressEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
        SendMessageW(statusLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
        SendMessageW(addressEdit_, EM_SETLIMITTEXT, 2048, 0);
        SendMessageW(addressEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
        SetWindowSubclass(addressEdit_, &Impl::addressProc, kAddressSubclassId,
                          reinterpret_cast<DWORD_PTR>(this));
        EnableWindow(backButton_, FALSE);
        EnableWindow(forwardButton_, FALSE);
        EnableWindow(reloadButton_, FALSE);
        EnableWindow(addressEdit_, FALSE);

        tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                   WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                                   CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr, instance_, nullptr);
        setTooltips(TTM_ADDTOOLW);
        return true;
    }

    void paint() {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd_, &ps);
        RECT client{};
        GetClientRect(hwnd_, &client);
        FillRect(dc, &client, whiteBrush_);
        RECT toolbar{0, 0, client.right, S(34)};
        FillRect(dc, &toolbar, toolbarBrush_);
        RECT divider{0, toolbar.bottom - S(1), client.right, toolbar.bottom};
        FillRect(dc, &divider, dividerBrush_);
        if (statusVisible_) {
            RECT strip{0, client.bottom - S(22), client.right, client.bottom};
            FillRect(dc, &strip, statusError_ ? errorBrush_ : toolbarBrush_);
        }
        bool enabled = IsWindowEnabled(addressEdit_) != FALSE;
        bool focused = enabled && GetFocus() == addressEdit_;
        pw::theme::roundedBox(dc, addressRect_, S(14), enabled ? pw::theme::kSurface : pw::theme::kInputDisabled,
                              focused ? pw::theme::kAccent : pw::theme::kBorder);
        RECT icon{addressRect_.left + S(3), addressRect_.top, addressRect_.left + S(25), addressRect_.bottom};
        auto previous = SelectObject(dc, fontIcon_);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, focused ? pw::theme::kAccent : pw::theme::kTextSecondary);
        DrawTextW(dc, L"\uE774", -1, &icon, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, previous);
        EndPaint(hwnd_, &ps);
    }

    void drawIconButton(const DRAWITEMSTRUCT& item) {
        bool disabled = (item.itemState & ODS_DISABLED) != 0;
        bool pressed = (item.itemState & ODS_SELECTED) != 0;
        bool hot = (item.itemState & ODS_HOTLIGHT) != 0 && !disabled;
        COLORREF background = pw::theme::kPage;
        if (!disabled && pressed) {
            background = pw::theme::kSecondaryPressed;
        } else if (hot) {
            background = pw::theme::kSecondaryHover;
        }
        FillRect(item.hDC, &item.rcItem, toolbarBrush_);
        if (pressed || hot) pw::theme::roundedBox(item.hDC, item.rcItem, S(12), background, background);
        wchar_t glyph[8]{};
        GetWindowTextW(item.hwndItem, glyph, static_cast<int>(std::size(glyph)));
        int oldMode = SetBkMode(item.hDC, TRANSPARENT);
        COLORREF oldColor = SetTextColor(item.hDC, disabled ? pw::theme::kTextDisabled : pw::theme::kText);
        HFONT oldFont = static_cast<HFONT>(SelectObject(item.hDC, fontIcon_));
        DrawTextW(item.hDC, glyph, -1, const_cast<RECT*>(&item.rcItem),
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(item.hDC, oldFont);
        SetTextColor(item.hDC, oldColor);
        SetBkMode(item.hDC, oldMode);
        if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0) {
            RECT focusRect = item.rcItem;
            InflateRect(&focusRect, -S(4), -S(4));
            DrawFocusRect(item.hDC, &focusRect);
        }
    }

    void layout() {
        if (!hwnd_) return;
        RECT client{};
        GetClientRect(hwnd_, &client);
        int width = client.right;
        int height = client.bottom;
        int toolbarHeight = S(34);
        int buttonWidth = S(28);
        int buttonHeight = S(28);
        int buttonY = S(3);
        int x = S(4);
        MoveWindow(backButton_, x, buttonY, buttonWidth, buttonHeight, TRUE);
        x += buttonWidth;
        MoveWindow(forwardButton_, x, buttonY, buttonWidth, buttonHeight, TRUE);
        x += buttonWidth;
        MoveWindow(reloadButton_, x, buttonY, buttonWidth, buttonHeight, TRUE);
        x += buttonWidth;
        int addressLeft = x + S(4);
        addressRect_ = RECT{addressLeft, S(4), std::max(addressLeft + S(80), width - S(7)), toolbarHeight - S(4)};
        int left = addressLeft + S(27);
        int editHeight = S(18);
        MoveWindow(addressEdit_, left, (toolbarHeight - editHeight) / 2,
                   addressRect_.right - left - S(9), editHeight, TRUE);

        int statusHeight = S(22);
        int statusTop = statusVisible_ ? height - statusHeight : height;
        MoveWindow(statusLabel_, S(8), statusTop, std::max(S(60), width - S(16)), statusHeight, TRUE);
        int hostTop = toolbarHeight;
        int hostBottom = statusVisible_ ? statusTop : height;
        int hostWidth = std::max(S(100), width);
        int hostHeight = std::max(S(40), hostBottom - hostTop);
        MoveWindow(webHost_, 0, hostTop, hostWidth, hostHeight, TRUE);
        if (controller_) {
            RECT bounds{0, 0, hostWidth, hostHeight};
            controller_->put_Bounds(bounds);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void showStatus(const std::wstring& text, bool error) {
        statusVisible_ = !text.empty();
        statusError_ = error;
        if (statusLabel_) {
            SetWindowTextW(statusLabel_, text.c_str());
            ShowWindow(statusLabel_, statusVisible_ ? SW_SHOW : SW_HIDE);
        }
        if (hwnd_) {
            layout();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void clearStatus() {
        if (!statusVisible_ && !statusError_) return;
        showStatus(L"", false);
    }

    void setToolbarEnabled(bool enabled) {
        EnableWindow(reloadButton_, enabled);
        EnableWindow(addressEdit_, enabled);
        if (!enabled && backButton_) EnableWindow(backButton_, FALSE);
        if (!enabled && forwardButton_) EnableWindow(forwardButton_, FALSE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void newWindow(ICoreWebView2NewWindowRequestedEventArgs* args) {
        args->put_Handled(TRUE);
        auto popup = std::make_shared<Impl>(instance_, log_, this);
        if (FAILED(args->GetDeferral(&popup->deferral_))) return;
        popup->request_ = args;
        if (popup->open(hwnd_, proxyHost_, proxyPort_)) popups_.push_back(popup);
        else popup->finishRequest();
    }

    void finishRequest() {
        if (!deferral_) return;
        auto deferral = std::move(deferral_);
        request_.Reset();
        deferral->Complete();
    }

    void failInit(HRESULT hr) {
        finishRequest();
        if (!hwnd_) return;
        std::wstring message = p::tr(L"WebView2 failed to start (", L"WebView2 启动失败（") + hresultText(hr) +
            p::tr(L"). Install or repair Microsoft Edge WebView2 Runtime.", L"）。请安装或修复 Microsoft Edge WebView2 运行时。");
        showStatus(message, true);
        setToolbarEnabled(false);
        if (log_) log_(message);
    }

    void initWebView() {
        ++generation_;
        const uint64_t generation = generation_;
        showStatus(p::tr(L"Starting browser...", L"正在启动浏览器…"), false);
        std::wstring arguments = L"--proxy-server=http://" + proxyHost_ + L":" +
                                 std::to_wstring(proxyPort_) +
                                 L" --proxy-bypass-list=<-loopback> --disable-quic --disable-background-networking --disable-component-update";
        constexpr auto key = L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS";
        DWORD size = GetEnvironmentVariableW(key, nullptr, 0);
        std::wstring previous(size, L'\0');
        if (size) GetEnvironmentVariableW(key, previous.data(), size);
        if (!SetEnvironmentVariableW(key, arguments.c_str())) {
            failInit(HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        ComPtr<EnvironmentCompletedHandler> handler(new EnvironmentCompletedHandler(
            [weak = weak_from_this(), generation](HRESULT error, ICoreWebView2Environment* environment) {
                if (auto self = weak.lock()) self->onEnvironment(generation, error, environment);
            }));
        HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, userDataFolder().c_str(), nullptr,
                                                              handler.Get());
        SetEnvironmentVariableW(key, size ? previous.c_str() : nullptr);
        if (FAILED(hr)) failInit(hr);
    }

    void onEnvironment(uint64_t generation, HRESULT error, ICoreWebView2Environment* environment) {
        if (generation != generation_ || !hwnd_) return;
        if (FAILED(error) || !environment) {
            failInit(FAILED(error) ? error : E_FAIL);
            return;
        }
        environment_ = environment;
        ComPtr<ControllerCompletedHandler> handler(new ControllerCompletedHandler(
            [weak = weak_from_this(), generation](HRESULT errorCode, ICoreWebView2Controller* controller) {
                if (auto self = weak.lock()) self->onController(generation, errorCode, controller);
            }));
        HRESULT hr;
        // Ephemeral sessions discard their own data without deleting the normal profile.
        if (ephemeral_) {
            ComPtr<ICoreWebView2Environment10> env;
            ComPtr<ICoreWebView2ControllerOptions> opts;
            hr = environment_.As(&env);
            if (SUCCEEDED(hr)) hr = env->CreateCoreWebView2ControllerOptions(&opts);
            if (SUCCEEDED(hr)) hr = opts->put_IsInPrivateModeEnabled(TRUE);
            if (SUCCEEDED(hr)) hr = env->CreateCoreWebView2ControllerWithOptions(webHost_, opts.Get(), handler.Get());
        } else hr = environment_->CreateCoreWebView2Controller(webHost_, handler.Get());
        if (FAILED(hr)) failInit(hr);
    }

    void onController(uint64_t generation, HRESULT error, ICoreWebView2Controller* controller) {
        if (generation != generation_ || !hwnd_) return;
        if (FAILED(error) || !controller) {
            failInit(FAILED(error) ? error : E_FAIL);
            return;
        }
        controller_ = controller;
        controller_->put_IsVisible(TRUE);
        HRESULT hr = controller_->get_CoreWebView2(webview_.GetAddressOf());
        if (FAILED(hr) || !webview_) {
            failInit(FAILED(hr) ? hr : E_FAIL);
            return;
        }
        layout();

        auto popup = Microsoft::WRL::Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [weak = weak_from_this(), generation](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                if (auto self = weak.lock(); self && generation == self->generation_) self->newWindow(args);
                return S_OK;
            });
        hr = webview_->add_NewWindowRequested(popup.Get(), &popupToken_);
        if (FAILED(hr)) { failInit(hr); return; }
        auto close = Microsoft::WRL::Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
            [weak = weak_from_this(), generation](ICoreWebView2*, IUnknown*) -> HRESULT {
                if (auto self = weak.lock(); self && generation == self->generation_ && self->hwnd_)
                    PostMessageW(self->hwnd_, WM_CLOSE, 0, 0);
                return S_OK;
            });
        webview_->add_WindowCloseRequested(close.Get(), &closeToken_);

        ComPtr<SourceChangedHandler> source(new SourceChangedHandler(
            [weak = weak_from_this(), generation](ICoreWebView2* sender) {
                if (auto self = weak.lock(); self && generation == self->generation_ && self->hwnd_) self->onSourceChanged(sender);
            }));
        if (SUCCEEDED(webview_->add_SourceChanged(source.Get(), &sourceToken_))) {
            sourceTokenValid_ = true;
        }
        ComPtr<HistoryChangedHandler> history(new HistoryChangedHandler(
            [weak = weak_from_this(), generation](ICoreWebView2*) {
                if (auto self = weak.lock(); self && generation == self->generation_ && self->hwnd_) self->updateHistory();
            }));
        if (SUCCEEDED(webview_->add_HistoryChanged(history.Get(), &historyToken_))) {
            historyTokenValid_ = true;
        }
        ComPtr<TitleChangedHandler> title(new TitleChangedHandler(
            [weak = weak_from_this(), generation](ICoreWebView2* sender) {
                if (auto self = weak.lock(); self && generation == self->generation_ && self->hwnd_) self->updateTitle(sender);
            }));
        if (SUCCEEDED(webview_->add_DocumentTitleChanged(title.Get(), &titleToken_))) {
            titleTokenValid_ = true;
        }
        ComPtr<NavigationCompletedHandler> completed(new NavigationCompletedHandler(
            [weak = weak_from_this(), generation](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) {
                if (auto self = weak.lock(); self && generation == self->generation_ && self->hwnd_) self->onNavigationCompleted(sender, args);
            }));
        if (SUCCEEDED(webview_->add_NavigationCompleted(completed.Get(), &navigationToken_))) {
            navigationTokenValid_ = true;
        }

        setToolbarEnabled(true);
        updateHistory();
        clearStatus();
        if (request_) {
            // WebView2 binds the opener and navigates this fresh view after the deferral completes.
            hr = request_->put_NewWindow(webview_.Get());
            if (FAILED(hr)) { failInit(hr); return; }
            finishRequest();
            return;
        }
        webview_->Navigate(p::homepage.c_str());
        SetFocus(addressEdit_);
        SendMessageW(addressEdit_, EM_SETSEL, 0, -1);
        if (log_) log_(L"Browser opened.");
    }

    void clearData(Data kind) {
        bool cleared = kind == Data::Cache || history_.clear();
        ComPtr<ICoreWebView2_13> view;
        ComPtr<ICoreWebView2Profile> profile;
        ComPtr<ICoreWebView2Profile2> data;
        ComPtr<ClearHandler> handler(new ClearHandler(owner_, cleared));
        if (!webview_ || FAILED(webview_.As(&view)) || FAILED(view->get_Profile(&profile)) ||
            FAILED(profile.As(&data))) {
            handler->Invoke(E_FAIL);
            return;
        }
        HRESULT result;
        if (kind == Data::All) {
            result = data->ClearBrowsingDataAll(handler.Get());
        } else {
            auto kinds = kind == Data::History ? COREWEBVIEW2_BROWSING_DATA_KINDS_BROWSING_HISTORY :
                COREWEBVIEW2_BROWSING_DATA_KINDS_DISK_CACHE | COREWEBVIEW2_BROWSING_DATA_KINDS_CACHE_STORAGE;
            result = data->ClearBrowsingData(kinds, handler.Get());
        }
        if (FAILED(result)) handler->Invoke(result);
    }

    void releaseWebView() {
        ++generation_;
        finishRequest();
        if (webview_) {
            webview_->remove_NewWindowRequested(popupToken_);
            webview_->remove_WindowCloseRequested(closeToken_);
            if (sourceTokenValid_) webview_->remove_SourceChanged(sourceToken_);
            if (historyTokenValid_) webview_->remove_HistoryChanged(historyToken_);
            if (titleTokenValid_) webview_->remove_DocumentTitleChanged(titleToken_);
            if (navigationTokenValid_) webview_->remove_NavigationCompleted(navigationToken_);
        }
        sourceTokenValid_ = false;
        historyTokenValid_ = false;
        titleTokenValid_ = false;
        navigationTokenValid_ = false;
        if (controller_) controller_->Close();
        webview_.Reset();
        controller_.Reset();
        environment_.Reset();
    }

    void syncAddress(ICoreWebView2* sender) {
        LPWSTR uri = nullptr;
        if (SUCCEEDED(sender->get_Source(&uri)) && uri) {
            if (addressEdit_) SetWindowTextW(addressEdit_, uri);
            CoTaskMemFree(uri);
        }
    }

    void onSourceChanged(ICoreWebView2* sender) {
        syncAddress(sender);
        clearStatus();
    }

    void onNavigationCompleted(ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) {
        BOOL success = FALSE;
        COREWEBVIEW2_WEB_ERROR_STATUS error = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
        if (args) {
            args->get_IsSuccess(&success);
            args->get_WebErrorStatus(&error);
        }
        if (success) {
            if (!ephemeral_) {
                LPWSTR uri = nullptr;
                if (SUCCEEDED(sender->get_Source(&uri)) && uri) {
                    addresses().remember(uri);
                    CoTaskMemFree(uri);
                }
            }
            clearStatus();
        } else {
            showStatus(p::tr(L"Couldn't load page: ", L"无法加载网页：") + navigationErrorText(error), true);
        }
        updateHistory();
        updateTitle(sender);
    }

    void updateHistory() {
        if (!webview_ || !hwnd_) return;
        BOOL back = FALSE;
        BOOL forward = FALSE;
        webview_->get_CanGoBack(&back);
        webview_->get_CanGoForward(&forward);
        EnableWindow(backButton_, back);
        EnableWindow(forwardButton_, forward);
        InvalidateRect(backButton_, nullptr, FALSE);
        InvalidateRect(forwardButton_, nullptr, FALSE);
    }

    void updateTitle(ICoreWebView2* sender) {
        if (!sender || !hwnd_) return;
        LPWSTR title = nullptr;
        if (SUCCEEDED(sender->get_DocumentTitle(&title)) && title) {
            std::wstring text = title;
            CoTaskMemFree(title);
            SetWindowTextW(hwnd_, text.empty() ? windowTitle() : text.c_str());
        }
    }

    AddressHistory& addresses() { return parent_ ? parent_->addresses() : history_; }

    void completeAddress() {
        DWORD start = 0, end = 0;
        SendMessageW(addressEdit_, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        auto prefix = controlText(addressEdit_);
        suggestedUrl_.clear();
        if (start != end || end != prefix.size()) return;
        auto match = addresses().complete(prefix);
        if (match.url.empty()) return;
        SendMessageW(addressEdit_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(match.suffix.c_str()));
        SendMessageW(addressEdit_, EM_SETSEL, end, -1);
        suggestedUrl_ = std::move(match.url);
    }

    void navigateFromAddress() {
        if (!webview_ || !addressEdit_) return;
        std::wstring url = suggestedUrl_.empty() ? trim(controlText(addressEdit_)) : suggestedUrl_;
        if (url.empty()) return;
        if (!hasPrefixIgnoreCase(url, L"http://") && !hasPrefixIgnoreCase(url, L"https://")) {
            if (url.find(L"://") != std::wstring::npos) {
                showStatus(p::tr(L"Only HTTP and HTTPS addresses are supported.", L"仅支持 HTTP 和 HTTPS 地址。"), true);
                return;
            }
            url = L"https://" + url;
        }
        clearStatus();
        SetWindowTextW(addressEdit_, url.c_str());
        webview_->Navigate(url.c_str());
    }

    HINSTANCE instance_ = nullptr;
    Log log_;
    Impl* parent_ = nullptr;
    std::vector<std::shared_ptr<Impl>> popups_;
    ComPtr<ICoreWebView2NewWindowRequestedEventArgs> request_;
    ComPtr<ICoreWebView2Deferral> deferral_;
    EventRegistrationToken popupToken_{}, closeToken_{};
    bool ephemeral_ = false;
    AddressHistory history_;
    std::wstring suggestedUrl_;
    bool registered_ = false;
    bool hostRegistered_ = false;
    WNDCLASSEXW wc_{};
    int dpi_ = 96;
    double scale_ = 1.0;
    HFONT fontBody_ = nullptr;
    HFONT fontSmall_ = nullptr;
    HFONT fontIcon_ = nullptr;
    HBRUSH whiteBrush_ = nullptr;
    HBRUSH toolbarBrush_ = nullptr;
    HBRUSH dividerBrush_ = nullptr;
    HBRUSH disabledBrush_ = nullptr;
    HBRUSH errorBrush_ = nullptr;

    HWND owner_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND backButton_ = nullptr;
    HWND forwardButton_ = nullptr;
    HWND reloadButton_ = nullptr;
    HWND addressEdit_ = nullptr;
    HWND statusLabel_ = nullptr;
    HWND webHost_ = nullptr;
    HWND tooltip_ = nullptr;
    RECT addressRect_{};
    bool statusVisible_ = false;
    bool statusError_ = false;
    std::wstring proxyHost_ = L"127.0.0.1";
    uint16_t proxyPort_ = 7890;

    uint64_t generation_ = 0;
    ComPtr<ICoreWebView2Environment> environment_;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> webview_;
    EventRegistrationToken sourceToken_{};
    EventRegistrationToken historyToken_{};
    EventRegistrationToken titleToken_{};
    EventRegistrationToken navigationToken_{};
    bool sourceTokenValid_ = false;
    bool historyTokenValid_ = false;
    bool titleTokenValid_ = false;
    bool navigationTokenValid_ = false;
};

BrowserWindow::BrowserWindow(HINSTANCE instance, Log log)
    : impl_(std::make_shared<Impl>(instance, std::move(log))) {}

BrowserWindow::~BrowserWindow() = default;

bool BrowserWindow::open(HWND owner, const std::wstring& proxyHost, uint16_t proxyPort) {
    return impl_->open(owner, proxyHost, proxyPort);
}

void BrowserWindow::clearData(Data kind) { impl_->clearData(kind); }

void BrowserWindow::close() { impl_->close(); }

bool BrowserWindow::isOpen() const { return impl_->isOpen(); }

void BrowserWindow::refreshLanguage() { impl_->refreshLanguage(); }

void BrowserWindow::refreshTheme() { impl_->refreshTheme(); }

namespace {

constexpr wchar_t kDocumentClass[] = L"PicoWispDocumentWindow";
constexpr wchar_t kDocumentHostClass[] = L"PicoWispDocumentHost";

}  // namespace

struct DocumentWindow::Impl {
    explicit Impl(HINSTANCE instance) : instance_(instance) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = &Impl::windowProc;
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON));
        wc.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_PICOWISP_ICON), IMAGE_ICON,
                                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        wc.lpszClassName = kDocumentClass;
        registered_ = RegisterClassExW(&wc) != 0;
        WNDCLASSEXW host{sizeof(host)};
        host.lpfnWndProc = DefWindowProcW;
        host.hInstance = instance_;
        host.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        host.lpszClassName = kDocumentHostClass;
        hostRegistered_ = RegisterClassExW(&host) != 0;
    }

    ~Impl() {
        close();
        if (registered_) UnregisterClassW(kDocumentClass, instance_);
        if (hostRegistered_) UnregisterClassW(kDocumentHostClass, instance_);
    }

    int S(int value) const { return static_cast<int>(value * scale_ + 0.5); }

    void setDpi(UINT dpi) {
        dpi_ = dpi ? static_cast<int>(dpi) : 96;
        scale_ = static_cast<double>(dpi_) / 96.0;
    }

    bool openNotices(HWND owner) {
        if (hwnd_) {
            if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            if (webview_) navigate();
            return true;
        }
        if (!registered_ || !hostRegistered_) return false;
        setDpi(owner ? GetDpiForWindow(owner) : GetDpiForSystem());
        DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        RECT frame{0, 0, S(960), S(720)};
        AdjustWindowRectExForDpi(&frame, style, FALSE, 0, static_cast<UINT>(dpi_));
        int width = frame.right - frame.left;
        int height = frame.bottom - frame.top;
        int x = 0, y = 0;
        RECT anchor{};
        if (owner && IsWindowVisible(owner) && !IsIconic(owner) && GetWindowRect(owner, &anchor)) {
            x = anchor.left + ((anchor.right - anchor.left) - width) / 2;
            y = anchor.top + ((anchor.bottom - anchor.top) - height) / 2;
        }
        MONITORINFO monitor{sizeof(monitor)};
        HMONITOR display = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                                 : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        if (GetMonitorInfoW(display, &monitor)) {
            const RECT& work = monitor.rcWork;
            width = std::min<int>(width, work.right - work.left);
            height = std::min<int>(height, work.bottom - work.top);
            if (!owner || !IsWindowVisible(owner) || IsIconic(owner)) {
                x = work.left + (work.right - work.left - width) / 2;
                y = work.top + (work.bottom - work.top - height) / 2;
            }
            x = std::max<int>(work.left, std::min<int>(x, work.right - width));
            y = std::max<int>(work.top, std::min<int>(y, work.bottom - height));
        }
        hwnd_ = CreateWindowExW(0, kDocumentClass, p::tr(L"Licenses & notices", L"许可与声明"), style, x, y, width, height,
                                nullptr, nullptr, instance_, this);
        if (!hwnd_) return false;
        pw::theme::titleBar(hwnd_);
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        UpdateWindow(hwnd_);
        SetForegroundWindow(hwnd_);
        initWebView();
        return true;
    }

    void close() {
        if (hwnd_) DestroyWindow(hwnd_);
    }

    bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

    void refreshLanguage() {
        if (hwnd_) SetWindowTextW(hwnd_, p::tr(L"Licenses & notices", L"许可与声明"));
    }

    void refreshTheme() {
        if (!hwnd_) return;
        pw::theme::titleBar(hwnd_);
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
    }

    static std::wstring profileFolder() {
        return p::root + L"\\DocumentWebView2";
    }

    bool noticesHtml(std::wstring& html) const {
        HRSRC resource = FindResourceW(instance_, MAKEINTRESOURCEW(PW_NOTICES_RESOURCE), RT_RCDATA);
        if (!resource) return false;
        DWORD size = SizeofResource(instance_, resource);
        HGLOBAL block = LoadResource(instance_, resource);
        const char* bytes = block && size ? static_cast<const char*>(LockResource(block)) : nullptr;
        if (!bytes) return false;
        int characters = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, static_cast<int>(size), nullptr, 0);
        if (characters <= 0) return false;
        html.resize(static_cast<size_t>(characters));
        return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, static_cast<int>(size),
                                   html.data(), characters) == characters;
    }

    void layout() {
        if (!hwnd_) return;
        RECT client{};
        GetClientRect(hwnd_, &client);
        if (webHost_) MoveWindow(webHost_, 0, 0, client.right, client.bottom, TRUE);
        if (controller_) {
            RECT bounds{0, 0, client.right, client.bottom};
            controller_->put_Bounds(bounds);
        }
        if (message_) MoveWindow(message_, S(28), S(28), std::max(0, static_cast<int>(client.right) - S(56)),
                                 std::max(0, static_cast<int>(client.bottom) - S(56)), TRUE);
    }

    void showMessage(const std::wstring& text) {
        if (!hwnd_) return;
        if (message_) DestroyWindow(message_);
        if (webHost_) ShowWindow(webHost_, SW_HIDE);
        message_ = CreateWindowExW(0, L"STATIC", text.c_str(), WS_CHILD | WS_VISIBLE | SS_CENTER | SS_NOPREFIX,
                                   S(28), S(28), S(300), S(120), hwnd_, nullptr, instance_, nullptr);
        if (message_) SendMessageW(message_, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
        layout();
    }

    void failInit(HRESULT hr) {
        showMessage(p::tr(L"WebView2 failed to start (", L"WebView2 启动失败（") + hresultText(hr) +
                    p::tr(L"). Install or repair Microsoft Edge WebView2 Runtime.",
                            L"）。请安装或修复 Microsoft Edge WebView2 运行时。"));
    }

    void initWebView() {
        uint64_t generation = ++generation_;
        ComPtr<EnvironmentCompletedHandler> handler(new EnvironmentCompletedHandler(
            [this, generation](HRESULT error, ICoreWebView2Environment* environment) {
                onEnvironment(generation, error, environment);
            }));
        HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, profileFolder().c_str(), nullptr, handler.Get());
        if (FAILED(hr)) failInit(hr);
    }

    void onEnvironment(uint64_t generation, HRESULT error, ICoreWebView2Environment* environment) {
        if (generation != generation_ || !hwnd_) return;
        if (FAILED(error) || !environment) {
            failInit(FAILED(error) ? error : E_FAIL);
            return;
        }
        environment_ = environment;
        ComPtr<ControllerCompletedHandler> handler(new ControllerCompletedHandler(
            [this, generation](HRESULT result, ICoreWebView2Controller* controller) {
                onController(generation, result, controller);
            }));
        HRESULT hr = environment_->CreateCoreWebView2Controller(webHost_, handler.Get());
        if (FAILED(hr)) failInit(hr);
    }

    void onController(uint64_t generation, HRESULT error, ICoreWebView2Controller* controller) {
        if (generation != generation_ || !hwnd_) return;
        if (FAILED(error) || !controller) {
            failInit(FAILED(error) ? error : E_FAIL);
            return;
        }
        controller_ = controller;
        controller_->put_IsVisible(TRUE);
        HRESULT hr = controller_->get_CoreWebView2(webview_.GetAddressOf());
        if (FAILED(hr) || !webview_) {
            failInit(FAILED(hr) ? hr : E_FAIL);
            return;
        }
        layout();
        navigate();
        SetFocus(webHost_);
    }

    void navigate() {
        if (!webview_) return;
        std::wstring html;
        if (!noticesHtml(html)) {
            failInit(E_FAIL);
            return;
        }
        webview_->NavigateToString(html.c_str());
    }

    void releaseWebView() {
        ++generation_;
        if (controller_) controller_->Close();
        webview_.Reset();
        controller_.Reset();
        environment_.Reset();
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        Impl* impl = nullptr;
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            impl = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl));
            impl->hwnd_ = hwnd;
        } else {
            impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (message == WM_NCDESTROY) {
            LRESULT result = DefWindowProcW(hwnd, message, wParam, lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (impl) impl->hwnd_ = nullptr;
            return result;
        }
        if (impl) return impl->handleMessage(hwnd, message, wParam, lParam);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    LRESULT handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                setDpi(GetDpiForWindow(hwnd));
                webHost_ = CreateWindowExW(0, kDocumentHostClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                           0, 0, 0, 0, hwnd, nullptr, instance_, nullptr);
                if (!webHost_) return -1;
                return 0;
            case WM_SIZE:
                layout();
                return 0;
            case WM_DPICHANGED: {
                setDpi(HIWORD(wParam));
                const auto& suggested = *reinterpret_cast<RECT*>(lParam);
                SetWindowPos(hwnd, nullptr, suggested.left, suggested.top, suggested.right - suggested.left,
                             suggested.bottom - suggested.top, SWP_NOZORDER | SWP_NOACTIVATE);
                layout();
                return 0;
            }
            case WM_GETMINMAXINFO: {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                info->ptMinTrackSize = POINT{S(480), S(340)};
                return 0;
            }
            case WM_CLOSE:
                DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY:
                releaseWebView();
                message_ = nullptr;
                webHost_ = nullptr;
                hwnd_ = nullptr;
                return 0;
            default:
                return DefWindowProcW(hwnd, message, wParam, lParam);
        }
    }

    HINSTANCE instance_ = nullptr;
    bool registered_ = false;
    bool hostRegistered_ = false;
    int dpi_ = 96;
    double scale_ = 1.0;
    HWND hwnd_ = nullptr;
    HWND webHost_ = nullptr;
    HWND message_ = nullptr;
    uint64_t generation_ = 0;
    ComPtr<ICoreWebView2Environment> environment_;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> webview_;
};

DocumentWindow::DocumentWindow(HINSTANCE instance) : impl_(std::make_unique<Impl>(instance)) {}

DocumentWindow::~DocumentWindow() = default;

bool DocumentWindow::openNotices(HWND owner) {
    return impl_->openNotices(owner);
}

void DocumentWindow::close() { impl_->close(); }

bool DocumentWindow::visible() const { return impl_->visible(); }

void DocumentWindow::refreshLanguage() { impl_->refreshLanguage(); }

void DocumentWindow::refreshTheme() { impl_->refreshTheme(); }
