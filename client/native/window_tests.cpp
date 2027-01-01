// In-process tests for window messages that carry pointers. No serial port is opened.
#include "main.cpp"
#include <cstdio>

namespace pw {
struct PicoSessionTest {
    static void setOpen(PicoSession& session, bool open) { session.open_.store(open); }

    static void open(PicoSession& session, uint8_t id, const std::string& host, uint16_t port) {
        session.tunnels_.resize(session.streams_.size());
        session.streams_[id] = std::make_shared<PicoStream>(std::weak_ptr<PicoSession>{}, id);
        session.tunnels_[id] = {session.nextSerial_.fetch_add(1, std::memory_order_relaxed), host, {}, port, false};
        session.processFrame(MessageType::TcpOpened, {id, 0x64, 0x00});
    }

    static void target(PicoSession& session, uint8_t id, uint16_t port, std::vector<uint8_t> ip) {
        std::vector<uint8_t> payload{id, ip[0], ip[1], ip[2], ip[3]};
        payload.push_back(static_cast<uint8_t>(port & 0xFF));
        payload.push_back(static_cast<uint8_t>(port >> 8));
        session.processFrame(MessageType::TcpTarget, payload);
    }

    static void close(PicoSession& session, uint8_t id) {
        session.processFrame(MessageType::TcpClosed, {id, 0});
    }

    static bool rejectsStaleWrite(PicoSession& session, PicoStream& stale) {
        return !session.writeFrames(encodeFrame(MessageType::TcpFin), &stale) && !session.lost_;
    }

    static void lose(PicoSession& session) { session.handleLost(L"simulated loss"); }

    static void attach(PicoSession& session, uint8_t id, std::shared_ptr<ConnectionActivity> activity) {
        session.attachActivity(session.streams_[id].get(), std::move(activity));
    }
};

struct ProxyServerTest {
    static void setStats(ProxyServer& server, uint64_t requests, uint64_t bytesUp, uint64_t bytesDown,
                         uint32_t active = 0) {
        server.requests_.store(requests);
        server.bytesUp_.store(bytesUp);
        server.bytesDown_.store(bytesDown);
        server.activeClients_.store(active);
    }
};
}  // namespace pw

namespace {
int runWindowChecks(App& app) {
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) >= MAX_PATH) return 1;
    std::wstring ini(path);
    ini.replace(ini.find_last_of(L"\\") + 1, std::wstring::npos, L"config.ini");
    for (auto key : {L"AutoUsb", L"RetryUsb", L"AutoProxy"}) {
        if (GetPrivateProfileIntW(L"Application", key, 1, ini.c_str()) != 0) return 1;
    }
    if (!app.create(SW_HIDE)) return 1;
    auto check = [](bool ok, const char* name) {
        if (!ok) { std::fprintf(stderr, "Failed: %s\n", name); std::exit(1); }
    };
    check(p::portable && !p::value[p::AutoUsb] && !p::value[p::RetryUsb], "isolated preferences");
    auto chooseLanguage = [&](p::UiLanguage choice) {
        SendMessageW(app.pref_[p::Language], CB_SETCURSEL, choice, 0);
        SendMessageW(app.hwnd_, WM_COMMAND, MAKEWPARAM(IDC_PREF + static_cast<int>(p::Language), CBN_SELCHANGE),
                     reinterpret_cast<LPARAM>(app.pref_[p::Language]));
    };
    check(p::value[p::Language] == p::Automatic &&
          p::resolveLanguage(p::Automatic, 0x0409) == p::English &&
          p::resolveLanguage(p::Automatic, 0x0804) == p::Simplified &&
          p::resolveLanguage(p::Automatic, 0x0404) == p::Traditional &&
          p::resolveLanguage(p::Automatic, 0x0c04) == p::Traditional, "automatic Windows display language");
    chooseLanguage(p::English);
    check(p::homepage == p::kBlankPage, "built-in browser starts at about:blank");
    check(!GetDlgItem(app.hwnd_, IDC_PROXY) && !GetDlgItem(app.hwnd_, IDC_BROWSER),
          "Home has no inline proxy or browser buttons");
    {
        HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(PW_NOTICES_RESOURCE), RT_RCDATA);
        DWORD bytes = resource ? SizeofResource(nullptr, resource) : 0;
        HGLOBAL block = resource ? LoadResource(nullptr, resource) : nullptr;
        const char* data = block && bytes ? static_cast<const char*>(LockResource(block)) : nullptr;
        auto contains = [&](const char* marker) {
            return data && std::search(data, data + bytes, marker, marker + std::strlen(marker)) != data + bytes;
        };
        check(!app.documents_->visible() && bytes > 100000 && contains("<!doctype html>") &&
              contains("<h2>Third-Party Notices</h2>") && contains("id=\"license-0\"") &&
              contains("GNU GENERAL PUBLIC LICENSE") && contains("id=\"license-11\"") &&
              contains("Copyright (C) Microsoft Corporation"),
              "embedded notices include the index and full license texts");
    }
    app.setPage(Page::Home);
    {
        bool originalGraph = p::value[p::Graph];
        p::value[p::Graph] = true;
        auto scanSession = std::make_shared<PicoSession>();
        PicoSessionTest::setOpen(*scanSession, true);
        app.session_ = scanSession;
        app.networks_.resize(24);
        app.populateNetworks(true);
        app.updateUiState();
        check(ListView_GetItemCount(app.networkView_) == 25 &&
              controlText(app.scanButton_) == tr(L"Hide list", L"隐藏列表"),
              "scan results offer a Hide list action");
        check((GetWindowLongPtrW(app.proxyStatsLabel_, GWL_STYLE) & SS_NOTIFY) &&
              (GetWindowLongPtrW(app.trafficStatsLabel_, GWL_STYLE) & SS_NOTIFY),
              "home statistics accept clicks");
        RECT originalWindow{};
        RECT originalClient{};
        GetWindowRect(app.hwnd_, &originalWindow);
        GetClientRect(app.hwnd_, &originalClient);
        SetWindowPos(app.hwnd_, nullptr, 0, 0,
                     app.S(510) + originalWindow.right - originalWindow.left - originalClient.right,
                     app.S(kMinClientHeight) + originalWindow.bottom - originalWindow.top - originalClient.bottom,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        app.layout();
        int graphWithList = app.trafficRect_.bottom - app.trafficRect_.top;
        app.scanClicked();
        check(!app.scanning_ && ListView_GetItemCount(app.networkView_) == 0 &&
              controlText(app.scanButton_) == tr(L"Scan", L"扫描"),
              "Hide list collapses results without starting a scan");
        RECT dirty{};
        check(!GetUpdateRect(app.trafficStatsLabel_, &dirty, FALSE) &&
              !GetUpdateRect(app.hwnd_, &dirty, FALSE),
              "hiding scan results repaints the window before returning");
        app.layout();
        int graphWithoutList = app.trafficRect_.bottom - app.trafficRect_.top;
        check(graphWithList == app.S(74) && graphWithoutList == graphWithList,
              "enabled graph keeps its height with the Wi-Fi list open or closed");
        p::value[p::Graph] = false;
        app.layout();
        check(app.trafficRect_.bottom - app.trafficRect_.top == app.S(28),
              "disabled graph leaves only its headers regardless of scan results");
        p::value[p::Graph] = originalGraph;
        app.session_.reset();
        app.networks_.resize(24);
        app.populateNetworks(true);
        SetWindowPos(app.hwnd_, nullptr, originalWindow.left, originalWindow.top,
                     originalWindow.right - originalWindow.left, originalWindow.bottom - originalWindow.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        app.layout();
    }
    app.networks_.resize(24);
    app.populateNetworks(true);
    for (int dpi : {96, 120, 144, 192, 96}) {
        RECT bounds{0, 0, 560 * dpi / 96, 550 * dpi / 96};
        SendMessageW(app.hwnd_, WM_DPICHANGED, MAKEWPARAM(dpi, dpi), reinterpret_cast<LPARAM>(&bounds));
        RECT row{};
        check(ListView_GetItemRect(app.networkView_, 0, &row, LVIR_BOUNDS) &&
              row.bottom - row.top == MulDiv(kNetworkRowHeight, dpi, 96), "network row height");
        check(SendMessageW(app.portCombo_, CB_GETITEMHEIGHT, static_cast<WPARAM>(-1), 0) == MulDiv(22, dpi, 96), "combo height");
    }
    app.session_ = std::make_shared<PicoSession>();
    {
        uint64_t savedDown = app.downTotal_, savedUp = app.upTotal_;
        app.downTotal_ = 5ull * 1024ull * 1024ull;
        app.upTotal_ = 3ull * 1024ull * 1024ull;
        ProxyServer::Stats stats;
        stats.requests = 8;
        stats.activeClients = 1;
        stats.bytesDown = 1536;
        stats.bytesUp = 2048;
        app.details_->update(app.session_, L"127.0.0.1:7890", true, false, stats,
                             app.downTotal_, app.upTotal_);
        check(app.details_->rows_[7] == L"↓ 1.5 KB    ↑ 2.0 KB" &&
              app.details_->rows_[8] == L"↓ 5.0 MB    ↑ 3.0 MB",
              "network details separate session traffic from cumulative totals");
        app.updateProxyStats();
        check(controlText(app.trafficStatsLabel_) == L"↓ 0 B    ↑ 0 B",
              "home traffic shows only the current session");
        SendMessageW(app.hwnd_, WM_COMMAND, MAKEWPARAM(IDC_PROXY_STATS, STN_CLICKED),
                     reinterpret_cast<LPARAM>(app.proxyStatsLabel_));
        check(app.connections_->visible(), "home requests and connections open Connection details");
        app.connections_->close();
        SendMessageW(app.hwnd_, WM_COMMAND, MAKEWPARAM(IDC_TRAFFIC_STATS, STN_CLICKED),
                     reinterpret_cast<LPARAM>(app.trafficStatsLabel_));
        check(app.details_->visible() && app.details_->rows_[8] == L"↓ 5.0 MB    ↑ 3.0 MB",
              "home traffic opens Network details with cumulative totals");
        UpdateWindow(app.details_->window());
        check(app.details_->buffer_.bitmap != nullptr, "network details uses a back buffer");
        app.updateDetails();
        check(!GetUpdateRect(app.details_->window(), nullptr, FALSE), "unchanged details do not schedule a repaint");
        app.details_->close();
        app.downTotal_ = savedDown;
        app.upTotal_ = savedUp;
    }
    check(controlText(app.proxyInfoLabel_).empty(), "idle header has no proxy indicator");
    {
        app.proxy_ = std::make_unique<ProxyServer>(app.session_, uint16_t{0}, ProxyServer::LogCallback{}, "0.0.0.0");
        app.updateProxyInfo();
        check(controlText(app.proxyInfoLabel_) == tr(L"●  Proxy running", L"●  代理运行中"),
              "running proxy is reported in the header");
        RECT status{}, usb{}, menu{};
        GetWindowRect(app.proxyInfoLabel_, &status);
        GetWindowRect(app.connectionLabel_, &usb);
        GetWindowRect(app.menuButton_, &menu);
        check(status.left >= usb.right && status.right <= menu.left,
              "proxy indicator sits beside USB status without overlapping the menu");
        app.proxy_.reset();
        app.updateProxyInfo();
        check(controlText(app.proxyInfoLabel_).empty(), "stopped proxy clears the header indicator");
    }
    {
        uint64_t savedDown = app.downTotal_, savedUp = app.upTotal_;
        app.retired_ = {};
        app.traffic_.clear();
        app.lastStats_ = {};
        app.lastSample_ = 0;
        app.downTotal_ = app.upTotal_ = 0;
        app.proxy_ = std::make_unique<ProxyServer>(app.session_, uint16_t{0}, ProxyServer::LogCallback{}, "127.0.0.1");
        app.browserProxy_ = std::make_unique<ProxyServer>(app.session_, uint16_t{0}, ProxyServer::LogCallback{}, "127.0.0.1");
        ProxyServerTest::setStats(*app.proxy_, 3, 1500, 3000, 1);
        ProxyServerTest::setStats(*app.browserProxy_, 4, 500, 2000);
        app.updateProxyStats();
        check(app.traffic_.empty() && app.downTotal_ == 5000 && app.upTotal_ == 2000 &&
                  controlText(app.proxyStatsLabel_) == L"7 requests   ·   1 active" &&
                  controlText(app.trafficStatsLabel_) == L"↓ " + formatBytes(5000) + L"    ↑ " + formatBytes(2000),
              "session traffic combines proxy and browser listeners");
        auto sample = [&] {
            app.lastSample_ = GetTickCount64() - static_cast<ULONGLONG>(p::interval()) - 100;
            app.updateProxyStats();
        };
        app.retireStats(std::move(app.proxy_));
        ProxyServerTest::setStats(*app.browserProxy_, 5, 800, 3000);
        sample();
        check(!app.proxy_ && app.browserProxy_ && app.retired_.requests == 3 &&
                  app.traffic_.size() == 1 && app.traffic_.back().down > 0 && app.traffic_.back().up > 0 &&
                  controlText(app.proxyStatsLabel_) == L"8 requests   ·   0 active" &&
                  controlText(app.trafficStatsLabel_) == L"↓ " + formatBytes(6000) + L"    ↑ " + formatBytes(2300) &&
                  app.downTotal_ == 6000 && app.upTotal_ == 2300,
              "stopping the proxy keeps the browser session traffic and its graph");
        app.retireStats(std::move(app.browserProxy_));
        sample();
        check(app.traffic_.size() == 2 && app.retired_.requests == 8 &&
                  controlText(app.proxyStatsLabel_) == L"8 requests   ·   0 active" &&
                  controlText(app.trafficStatsLabel_) == L"↓ " + formatBytes(6000) + L"    ↑ " + formatBytes(2300) &&
                  app.downTotal_ == 6000 && app.upTotal_ == 2300,
              "stopping all listeners does not reset traffic accumulated in this session");
        app.proxy_.reset();
        app.browserProxy_.reset();
        app.retired_ = {};
        app.traffic_.clear();
        app.lastStats_ = {};
        app.lastSample_ = 0;
        app.downTotal_ = savedDown;
        app.upTotal_ = savedUp;
        app.updateProxyInfo();
    }
    app.profiles_ = {"Known", "", ""};
    app.createWifiDialog(L"Known", false, false, true);
    check(app.wifiDialog_ && !IsWindowEnabled(app.hwnd_), "modal Wi-Fi dialog");
    check(app.wifiDlgSlot_ && SendMessageW(app.wifiDlgSlot_, CB_GETCOUNT, 0, 0) == 3 &&
          SendMessageW(app.wifiDlgSlot_, CB_GETCURSEL, 0, 0) == 0, "saved Wi-Fi defaults to its slot");
    app.createWifiDialog(L"New", true, false);
    check(app.wifiDlgSlot_ && SendMessageW(app.wifiDlgSlot_, CB_GETCURSEL, 0, 0) == 1,
          "new Wi-Fi defaults to the first empty slot");
    PicoSessionTest::setOpen(*app.session_, true);
    SendMessageW(app.wifiDlgSlot_, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
    SendMessageW(app.wifiDlgConnect_, BM_CLICK, 0, 0);
    check(controlText(app.wifiDlgStatus_) == tr(L"Choose a Wi-Fi slot.", L"请选择要保存的槽位。") &&
          !app.wifiDlgConnecting_ && !app.wifiCommandBusy_ && IsWindowEnabled(app.wifiDlgSlot_) &&
          SendMessageW(app.wifiDlgSlot_, CB_GETCURSEL, 0, 0) == static_cast<LRESULT>(-1),
          "Wi-Fi connect requires a selected slot");
    SendMessageW(app.wifiDlgSlot_, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(5, 5));
    check(app.popup_ && GetWindow(app.popup_, GW_OWNER) == app.wifiDialog_ && app.commands_.size() == 3,
          "Wi-Fi slot click opens the dialog's dropdown");
    SendMessageW(app.popup_, WM_KEYDOWN, VK_HOME, 0);
    SendMessageW(app.popup_, WM_KEYDOWN, VK_DOWN, 0);
    SendMessageW(app.popup_, WM_KEYDOWN, VK_RETURN, 0);
    check(!app.popup_ && SendMessageW(app.wifiDlgSlot_, CB_GETCURSEL, 0, 0) == 1 &&
          controlText(app.wifiDlgStatus_).empty(), "slot selection clears the dialog validation error");
    PicoSessionTest::setOpen(*app.session_, false);
    std::wstring slotText(64, L'\0');
    auto slotLength = SendMessageW(app.wifiDlgSlot_, CB_GETLBTEXT, 1, reinterpret_cast<LPARAM>(slotText.data()));
    slotText.resize(static_cast<size_t>(std::max<LRESULT>(0, slotLength)));
    check(slotText == L"2 · Empty", "slot option names");
    RECT passwordBox{}, slotBox{}, statusBox{}, buttonsBox{};
    GetWindowRect(app.wifiDlgPassword_, &passwordBox);
    GetWindowRect(app.wifiDlgSlot_, &slotBox);
    GetWindowRect(app.wifiDlgStatus_, &statusBox);
    GetWindowRect(app.wifiDlgConnect_, &buttonsBox);
    check(slotBox.top >= passwordBox.bottom && statusBox.top > slotBox.top &&
          statusBox.bottom <= buttonsBox.top, "Wi-Fi slot dialog spacing");
    app.destroyWifiDialog();
    check(IsWindowEnabled(app.hwnd_), "Wi-Fi dialog releases its owner");
    app.createWifiDialog(L"Known", false, false, true);
    auto masked = [&] { return SendMessageW(app.wifiDlgPassword_, EM_GETPASSWORDCHAR, 0, 0) != 0; };
    auto toggle = [&] { SendMessageW(app.wifiDlgShow_, BM_CLICK, 0, 0); };
    check(!GetWindowTextLengthW(app.wifiDlgPassword_) && !IsWindowEnabled(app.wifiDlgShow_), "saved key stays on device");
    SetWindowTextW(app.wifiDlgPassword_, L"test-input");
    toggle();
    check(!masked(), "reveal typed input");
    SendMessageW(app.wifiDialog_, WM_ACTIVATE, WA_INACTIVE, 0);
    check(masked() && controlText(app.wifiDlgPassword_) == L"test-input", "remask when switching away");
    toggle();
    app.enableWifiDialogInputs(false);
    check(masked() && !IsWindowEnabled(app.wifiDlgShow_) && !IsWindowEnabled(app.wifiDlgSlot_), "lock dialog on connect");
    app.enableWifiDialogInputs(true);
    toggle();
    SetWindowTextW(app.wifiDlgPassword_, L"");
    check(masked() && !IsWindowEnabled(app.wifiDlgShow_), "remask on clear");
    check(app.session_->activeConnections().empty(), "no active connections initially");
    PicoSessionTest::open(*app.session_, 0, "example.com", 443);
    auto active = app.session_->activeConnections();
    check(active.size() == 1 && active[0].id == 0 && active[0].host == "example.com" &&
          active[0].ip.empty() && active[0].port == 443, "opened tunnel is listed before address arrives");
    PicoSessionTest::target(*app.session_, 0, 443, {93, 184, 216, 34});
    active = app.session_->activeConnections();
    check(active.size() == 1 && active[0].ip == "93.184.216.34" && active[0].port == 443,
          "resolved IPv4 and port are recorded");
    PicoSessionTest::open(*app.session_, 1, "192.168.1.9", 8080);
    active = app.session_->activeConnections();
    check(active.size() == 2 && active[1].id == 1 && active[1].host == "192.168.1.9" && active[1].port == 8080,
          "multiple tunnels keep their requested hosts");
    app.updateConnections();
    app.connections_->show(app.hwnd_);
    check(app.connections_->visible(), "active connections window shown");
    app.connections_->close();
    for (InfoWindow* info : {app.about_.get(), app.details_.get()}) {
        info->show(app.hwnd_);
        HWND infoWindow = info->window();
        RECT window{}, client{};
        GetWindowRect(infoWindow, &window);
        GetClientRect(infoWindow, &client);
        LONG_PTR style = GetWindowLongPtrW(infoWindow, GWL_STYLE);
        check(info->visible() && GetParent(infoWindow) == nullptr &&
              (style & (WS_CAPTION | WS_SYSMENU | WS_THICKFRAME)) == (WS_CAPTION | WS_SYSMENU) &&
              window.bottom - window.top > client.bottom && !GetDlgItem(infoWindow, kDismiss),
              "About and network details use native unowned frames without a custom close button");
        bool networkDetails = info == app.details_.get();
        HWND firstLink = GetDlgItem(infoWindow, networkDetails ? InfoWindow::kReportLink : InfoWindow::kGitHubLink);
        check(firstLink && IsWindowVisible(firstLink), "primary detail link is present");
        if (networkDetails) {
            check(!GetDlgItem(infoWindow, InfoWindow::kNoticesLink) &&
                      wcscmp(controlText(firstLink).c_str(),
                             tr(L"<a>Copy performance report</a>", L"<a>复制性能报告</a>")) == 0,
                  "network details keep only the report action");
        } else {
            HWND notices = GetDlgItem(infoWindow, InfoWindow::kNoticesLink);
            RECT githubRect{}, noticesRect{};
            GetWindowRect(firstLink, &githubRect);
            GetWindowRect(notices, &noticesRect);
            MapWindowPoints(nullptr, infoWindow, reinterpret_cast<POINT*>(&githubRect), 2);
            MapWindowPoints(nullptr, infoWindow, reinterpret_cast<POINT*>(&noticesRect), 2);
            check(notices && IsWindowVisible(notices), "About shows the notices link");
            check(wcscmp(controlText(firstLink).c_str(), L"<a>GitHub</a>") == 0 &&
                      wcscmp(controlText(notices).c_str(),
                             tr(L"<a>Licenses &amp; notices</a>", L"<a>许可与声明</a>")) == 0,
                  "About links use SysLink hyperlink markup");
            check(githubRect.right <= noticesRect.left && noticesRect.bottom <= client.bottom,
                  "About places repository and notices links inline above the footer");
            auto openGitHub = info->openGitHub;
            auto openNotices = info->openNotices;
            std::vector<int> opened;
            info->openGitHub = [&] { opened.push_back(InfoWindow::kGitHubLink); };
            info->openNotices = [&] { opened.push_back(InfoWindow::kNoticesLink); };
            for (int id : {static_cast<int>(InfoWindow::kGitHubLink), static_cast<int>(InfoWindow::kNoticesLink)}) {
                HWND control = GetDlgItem(infoWindow, id);
                RECT bounds{};
                GetClientRect(control, &bounds);
                LPARAM point = MAKELPARAM((bounds.right - bounds.left) / 2, (bounds.bottom - bounds.top) / 2);
                SendMessageW(control, WM_MOUSEMOVE, MK_LBUTTON, point);
                SendMessageW(control, WM_LBUTTONDOWN, MK_LBUTTON, point);
                SendMessageW(control, WM_LBUTTONUP, 0, point);
                check(!opened.empty() && opened.back() == id, "mouse click on each About hyperlink invokes its action");
            }
            info->openGitHub = std::move(openGitHub);
            info->openNotices = std::move(openNotices);
        }
        RECT before{};
        GetWindowRect(infoWindow, &before);
        SetWindowPos(infoWindow, nullptr, before.left + 35, before.top + 25, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        info->close();
        info->show(app.hwnd_);
        RECT after{};
        GetWindowRect(info->window(), &after);
        check(after.left == before.left + 35 && after.top == before.top + 25, "reopening keeps detail window position");
        info->close();
    }
    PicoSessionTest::close(*app.session_, 0);
    active = app.session_->activeConnections();
    check(active.size() == 1 && active[0].id == 1, "closed tunnel leaves the list");
    auto finished = app.session_->closedConnections();
    check(finished.size() == 1 && finished[0].connection.id == 0 && finished[0].connection.host == "example.com" &&
          finished[0].connection.ip == "93.184.216.34" && finished[0].connection.port == 443 &&
          finished[0].closedAt.time_since_epoch().count() > 0, "finished tunnel keeps its final details");
    PicoSessionTest::close(*app.session_, 1);
    active = app.session_->activeConnections();
    finished = app.session_->closedConnections();
    check(active.empty() && finished.size() == 2 && finished[1].connection.id == 1 &&
          finished[1].connection.host == "192.168.1.9", "closed history survives active list clearing");
    app.updateConnections();
    {
        auto session = std::make_shared<PicoSession>();
        PicoSessionTest::open(*session, 0, "old.example", 80);
        auto old = session->activeConnections().front();
        PicoSessionTest::close(*session, 0);
        PicoSessionTest::open(*session, 0, "replacement.example", 443);
        PicoSessionTest::open(*session, 1, "second.example", 443);
        auto first = std::make_shared<ConnectionActivity>();
        auto second = std::make_shared<ConnectionActivity>();
        PicoSessionTest::attach(*session, 0, first);
        PicoSessionTest::attach(*session, 1, second);
        auto snapshot = session->activeConnections();
        session->closeConnections({old.serial});
        check(!first->closeRequested && !second->closeRequested, "stale menu ignores reused tunnel ID");
        PicoStream stale(session, 0);
        check(PicoSessionTest::rejectsStaleWrite(*session, stale), "stale serial submission leaves new session intact");
        session->closeConnections({snapshot[1].serial});
        check(!first->closeRequested && second->closeRequested, "close only the selected connection");
        session->closeConnections({snapshot[0].serial, snapshot[1].serial});
        check(first->closeRequested && second->closeRequested, "close all connections in the snapshot");

        auto lostSession = std::make_shared<PicoSession>();
        PicoSessionTest::open(*lostSession, 0, "lost.example", 993);
        auto lostActivity = std::make_shared<ConnectionActivity>();
        lostActivity->protocol.store(TunnelProtocol::Tls);
        lostActivity->bytesUp.store(321);
        lostActivity->bytesDown.store(654);
        PicoSessionTest::attach(*lostSession, 0, lostActivity);
        PicoSessionTest::lose(*lostSession);
        auto closedOnLoss = lostSession->closedConnections();
        check(lostSession->activeConnections().empty() && closedOnLoss.size() == 1 &&
              closedOnLoss[0].connection.host == "lost.example" && closedOnLoss[0].connection.port == 993 &&
              closedOnLoss[0].connection.protocol == TunnelProtocol::Tls &&
              closedOnLoss[0].connection.bytesUp == 321 && closedOnLoss[0].connection.bytesDown == 654,
              "link loss moves active tunnels into closed history with final counters");
        auto bounded = std::make_shared<PicoSession>();
        for (int i = 0; i < 205; ++i) {
            std::string host = "history-" + std::to_string(i);
            PicoSessionTest::open(*bounded, 0, host, 443);
            PicoSessionTest::close(*bounded, 0);
        }
        auto retained = bounded->closedConnections();
        check(retained.size() == 200 && retained.front().connection.host == "history-5" &&
              retained.back().connection.host == "history-204", "closed history keeps the latest 200 tunnels");
    }

    using Clock = std::chrono::system_clock;
    struct Sample {
        const char* host;
        std::vector<uint8_t> ip;
        uint16_t port;
        TunnelProtocol protocol;
        const wchar_t* local;
        const wchar_t* process;
        const wchar_t* path;
        int seconds;
        uint64_t down, up;
    };
    const Sample samples[] = {
        {"bravo.example", {10, 0, 0, 20}, 8080, TunnelProtocol::Http, L"127.0.0.1:50001", L"chrome.exe",
         L"C:\\Apps\\chrome.exe", 300, 2048, 1024},
        {"alpha.example", {192, 168, 1, 5}, 443, TunnelProtocol::Https, L"127.0.0.1:50002", L"firefox.exe",
         L"C:\\Program Files\\firefox.exe", 500, 512, 4096},
        {"delta.example", {8, 8, 8, 8}, 80, TunnelProtocol::Http, L"127.0.0.1:50003", L"curl.exe",
         L"C:\\Tools\\curl.exe", 100, 1024, 512},
        {"charlie.example", {10, 0, 0, 3}, 53, TunnelProtocol::Dns, L"127.0.0.1:50004", L"msedge.exe", L"", 400,
         4096, 2048},
    };
    Clock::time_point base = Clock::from_time_t(1767225600);
    for (uint8_t id = 0; id < std::size(samples); ++id) {
        const Sample& sample = samples[id];
        PicoSessionTest::open(*app.session_, id, sample.host, sample.port);
        auto activity = std::make_shared<ConnectionActivity>();
        activity->protocol.store(sample.protocol);
        activity->localAddress = sample.local;
        activity->processName = sample.process;
        activity->processPath = sample.path;
        activity->startedAt = base + std::chrono::seconds(sample.seconds);
        activity->bytesUp.store(sample.up);
        activity->bytesDown.store(sample.down);
        PicoSessionTest::attach(*app.session_, id, activity);
        PicoSessionTest::target(*app.session_, id, sample.port, sample.ip);
    }
    app.updateConnections();
    auto& table = *app.connections_;
    check(table.hwnd_ && table.active_.size() == std::size(samples) && table.closed_.size() == 2,
          "connections window receives active and closed metadata rows");
    auto order = [&] {
        std::vector<int> ids;
        for (const auto& connection : table.active_) ids.push_back(connection.id);
        return ids;
    };
    auto expectOrder = [&](std::vector<int> expected, const char* label) {
        auto actual = order();
        if (actual != expected) {
            std::fprintf(stderr, "%s: got", label);
            for (int id : actual) std::fprintf(stderr, " %d", id);
            std::fprintf(stderr, "\n");
        }
        check(actual == expected, label);
    };
    using Sort = ConnectionsWindow::SortColumn;
    check(table.sort_ == Sort::Started && table.descending_, "newest connections sort first by default");
    expectOrder({1, 3, 0, 2}, "default start-time order");
    const auto& first = table.active_[0];
    check(first.id == 1 && first.protocol == TunnelProtocol::Https && first.processName == L"firefox.exe" &&
          first.localAddress == L"127.0.0.1:50002" && first.startedAt == base + std::chrono::seconds(500) &&
          first.bytesDown == 512 && first.bytesUp == 4096, "row carries all connection details");
    std::time_t firstTime = Clock::to_time_t(base + std::chrono::seconds(500));
    std::tm local{};
    wchar_t timeText[32]{};
    check(localtime_s(&local, &firstTime) == 0 &&
          wcsftime(timeText, _countof(timeText), L"%Y-%m-%d %H:%M:%S", &local) > 0, "test timestamp formatting");
    check(ConnectionsWindow::cellText(first, Sort::Protocol) == L"HTTPS", "protocol cell");
    check(ConnectionsWindow::cellText(first, Sort::Process) == L"firefox.exe", "process cell");
    check(ConnectionsWindow::cellText(first, Sort::LocalAddress) == L"127.0.0.1:50002", "local address cell");
    check(ConnectionsWindow::cellText(first, Sort::TargetAddress) == L"192.168.1.5:443",
          "target address and port share one cell");
    ActiveConnection unknownTarget = first;
    unknownTarget.ip.clear();
    check(ConnectionsWindow::cellText(unknownTarget, Sort::TargetAddress) == L"\u2014",
          "unknown target address shows a dash without a port");
    ActiveConnection sameIpLowerPort = first, sameIpHigherPort = first;
    sameIpLowerPort.port = 80;
    sameIpHigherPort.port = 443;
    check(table.compareColumn(sameIpLowerPort, sameIpHigherPort, Sort::TargetAddress) < 0,
          "equal target addresses sort by port");
    check(ConnectionsWindow::kColumnCount == 8, "target address replaces the separate port column");
    check(ConnectionsWindow::cellText(first, Sort::Started) == timeText, "start time cell");
    check(ConnectionsWindow::cellText(first, Sort::Downloaded) == L"512 B", "download cell");
    check(ConnectionsWindow::cellText(first, Sort::Uploaded) == L"4.0 KB", "upload cell");
    check(controlText(table.hwnd_) == tr(L"Connection details", L"连接详情"), "connection details window title");
    HWND tabActive = GetDlgItem(table.hwnd_, ConnectionsWindow::kTabActive);
    HWND tabClosed = GetDlgItem(table.hwnd_, ConnectionsWindow::kTabClosed);
    check(tabActive && tabClosed && controlText(tabActive) == tr(L"Active", L"活动") &&
          controlText(tabClosed) == tr(L"Closed", L"已关闭"), "active and closed tabs exist");
    check(table.tab_ == ConnectionsWindow::Tab::Active && table.rows().size() == 4, "active tab is selected by default");
    SendMessageW(tabClosed, BM_CLICK, 0, 0);
    check(table.tab_ == ConnectionsWindow::Tab::Closed && table.rows().size() == 2 &&
          table.rows()[0].host == "example.com" && table.rows()[1].host == "192.168.1.9",
          "closed tab lists finished tunnels independently of active rows");
    SendMessageW(tabActive, BM_CLICK, 0, 0);
    expectOrder({1, 3, 0, 2}, "switching tabs keeps active rows and sort order");
    check(table.sort_ == Sort::Started && table.descending_, "tab switch does not change sorting");
    const auto& chrome = *std::find_if(table.active_.begin(), table.active_.end(),
                                       [](const ActiveConnection& item) { return item.id == 0; });
    check(ConnectionsWindow::cellText(chrome, Sort::Downloaded) == L"2.0 KB" &&
          ConnectionsWindow::cellText(chrome, Sort::Uploaded) == L"1.0 KB", "KiB-based byte cells");
    check(formatBytes(1024ull * 1024ull * 1024ull) == L"1.0 GB" &&
          formatBytes(2ull * 1024ull * 1024ull * 1024ull * 1024ull) == L"2.0 TB", "large traffic units");

    table.show(app.hwnd_);
    check(table.visible(), "expanded connections window shown");
    auto chooseTheme = [&](int mode) {
        SendMessageW(app.pref_[p::Theme], CB_SETCURSEL, mode, 0);
        SendMessageW(app.hwnd_, WM_COMMAND, MAKEWPARAM(IDC_PREF + static_cast<int>(p::Theme), CBN_SELCHANGE),
                     reinterpret_cast<LPARAM>(app.pref_[p::Theme]));
    };
    auto brushColor = [](HBRUSH brush) {
        LOGBRUSH value{};
        GetObjectW(brush, sizeof(value), &value);
        return value.lbColor;
    };
    for (int mode : {1, 2, 1}) {
        chooseTheme(mode);
        COLORREF surface = mode == 2 ? RGB(29, 34, 42) : RGB(255, 255, 255);
        check(brushColor(app.whiteBrush_) == surface && brushColor(app.details_->white_) == surface &&
              brushColor(table.surface_) == surface && ListView_GetBkColor(app.networkView_) == surface &&
              table.visible(), "live theme updates the main window, network list and detail windows");
    }
    chooseTheme(0);
    SendMessageW(app.menuButton_, BM_CLICK, 0, 0);
    check(app.popup_ && !app.commands_.empty(), "top-right menu opens");
    for (int i = 0; i < static_cast<int>(app.commands_.size()); ++i) {
        const auto& item = app.commands_[i];
        if (!item.id || !item.enabled) continue;
        SendMessageW(app.popup_, WM_MOUSEMOVE, 0, MAKELPARAM(app.S(12), (item.top + item.bottom) / 2));
        UpdateWindow(app.popup_);
        check(app.hotCommand_ == i && app.menuBuffer_.bitmap, "menu hover updates the buffered highlight");
    }
    SendMessageW(app.popup_, WM_KEYDOWN, VK_ESCAPE, 0);
    chooseLanguage(p::Simplified);
    check(controlText(app.tabSettings_) == L"设置" && controlText(table.hwnd_) == L"连接详情",
          "live Simplified Chinese controls and details");
    chooseLanguage(p::Traditional);
    check(controlText(app.tabSettings_) == L"設置" && controlText(table.hwnd_) == L"連接詳情" &&
          controlText(tabClosed) == L"已關閉" && controlText(app.pref_[p::Language]) == L"繁體中文",
          "live Traditional Chinese controls and details");
    chooseLanguage(p::Automatic);
    check(p::language == p::resolveLanguage(p::Automatic, GetUserDefaultUILanguage()), "return to automatic language");
    chooseLanguage(p::English);
    check(controlText(app.tabSettings_) == L"Settings" && controlText(table.hwnd_) == L"Connection details",
          "return to English without recreating the connection window");
    LONG_PTR tableStyle = GetWindowLongPtrW(table.hwnd_, GWL_STYLE);
    check(GetParent(table.hwnd_) == nullptr && (tableStyle & WS_OVERLAPPEDWINDOW) == WS_OVERLAPPEDWINDOW &&
          !GetDlgItem(table.hwnd_, kDismiss), "connections uses a native unowned resizable frame");
    RECT area{}, reopened{};
    GetClientRect(table.hwnd_, &area);
    check(!table.vbarShown_ && !(GetWindowLongPtrW(table.hwnd_, GWL_STYLE) & WS_HSCROLL),
          "default connection details fits all rows without a horizontal scrollbar");
    auto columnsFill = [&]() {
        RECT client{};
        GetClientRect(table.hwnd_, &client);
        int expected = table.S(ConnectionsWindow::kTableLeft);
        for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) {
            if (table.columnWidth(i) <= 0 || table.columnLeft(i) != expected)
                return false;
            expected = table.columnLeft(i) + table.columnWidth(i) + table.S(ConnectionsWindow::kColumnGap);
        }
        return table.columnLeft(ConnectionsWindow::kColumnCount - 1) +
                       table.columnWidth(ConnectionsWindow::kColumnCount - 1) ==
               client.right - table.S(ConnectionsWindow::kTableLeft);
    };
    int defaultWidths[ConnectionsWindow::kColumnCount]{};
    for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) defaultWidths[i] = table.columnWidth(i);
    check(columnsFill(), "default connection details columns fill the client width");
    HDC measure = GetDC(table.hwnd_);
    auto fits = [&](HFONT font, const std::wstring& text, int width, const char* label) {
        HGDIOBJ previous = SelectObject(measure, font);
        SIZE extent{};
        bool ok = GetTextExtentPoint32W(measure, text.c_str(), static_cast<int>(text.size()), &extent) &&
                  extent.cx <= width;
        SelectObject(measure, previous);
        if (!ok) std::fprintf(stderr, "%s: needs %ld px, column has %d px\n", label, extent.cx, width);
        check(ok, label);
    };
    auto savedLanguage = p::language;
    for (auto language : {p::English, p::Simplified, p::Traditional}) {
        p::language = language;
        for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) {
            const auto& column = ConnectionsWindow::kColumns[i];
            fits(table.fontLabel_, std::wstring(tr(column.en, column.zh)) + L" \u25BC",
                 table.columnWidth(i), "localized header fits its column");
        }
    }
    p::language = savedLanguage;
    for (const auto& connection : table.active_) {
        for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) {
            const auto& column = ConnectionsWindow::kColumns[i];
            fits(table.fontBody_, ConnectionsWindow::cellText(connection, column.key), table.columnWidth(i),
                 "sample cell fits its column");
        }
    }
    ReleaseDC(table.hwnd_, measure);
    UpdateWindow(table.hwnd_);
    GetClientRect(table.hwnd_, &area);
    check(table.buffer_.dc && table.buffer_.bitmap && table.buffer_.width == area.right &&
          table.buffer_.height == area.bottom, "connections paint is buffered at the client size");
    auto headerIndex = [](Sort column) {
        for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) {
            if (ConnectionsWindow::kColumns[i].key == column) return i;
        }
        return -1;
    };
    auto clickHeader = [&](Sort key) {
        int column = headerIndex(key);
        int x = table.columnLeft(column) + table.columnWidth(column) / 2;
        int y = table.S((ConnectionsWindow::kHeaderTop + ConnectionsWindow::kHeaderBottom) / 2);
        SendMessageW(table.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    };
    clickHeader(Sort::Started);
    expectOrder({2, 0, 3, 1}, "click active header reverses start-time order");
    check(table.sort_ == Sort::Started && !table.descending_, "start-time sort toggles ascending");
    clickHeader(Sort::Process);
    expectOrder({0, 2, 1, 3}, "process sort ascending");
    check(table.sort_ == Sort::Process && !table.descending_, "new text column starts ascending");
    clickHeader(Sort::Process);
    expectOrder({3, 1, 2, 0}, "process sort descending");

    auto clickCell = [&](int column, int row) {
        int x = table.columnLeft(column) + table.columnWidth(column) / 2;
        int y = table.S(ConnectionsWindow::kRowTop + row * ConnectionsWindow::kRowHeight + 12);
        SendMessageW(table.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        SendMessageW(table.hwnd_, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    };
    std::wstring revealed;
    table.revealProcess = [&](const std::wstring& path) { revealed = path; };
    clickCell(3, 0);
    check(revealed.empty(), "process without a path is not a link");
    clickCell(2, 1);
    check(revealed.empty(), "non-process cells do not open a process");
    clickCell(3, 1);
    check(revealed == L"C:\\Program Files\\firefox.exe", "clicking a process filename reveals its file");
    revealed.clear();
    std::wstring copied;
    table.copyText = [&](const std::wstring& text) { copied = text; };
    auto drag = [&](int x1, int y1, int x2, int y2) {
        SendMessageW(table.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x1, y1));
        SendMessageW(table.hwnd_, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x2, y2));
        SendMessageW(table.hwnd_, WM_LBUTTONUP, 0, MAKELPARAM(x2, y2));
        UpdateWindow(table.hwnd_);
    };
    auto cellY = [&](int row) {
        return table.S(ConnectionsWindow::kRowTop + row * ConnectionsWindow::kRowHeight + 12);
    };
    struct MenuProbe { ConnectionsWindow& view; uint64_t serial; } probe{table, 0};
    auto inspectMenu = +[](HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) -> LRESULT {
        if (msg == WM_INITMENUPOPUP) {
            auto& state = *reinterpret_cast<MenuProbe*>(data);
            state.serial = state.view.menuSerial_;
            PostMessageW(window, WM_CANCELMODE, 0, 0);
        }
        return DefSubclassProc(window, msg, wp, lp);
    };
    SetWindowSubclass(table.hwnd_, inspectMenu, 1, reinterpret_cast<DWORD_PTR>(&probe));
    POINT menuPoint{table.columnLeft(0) + 2, cellY(1)};
    ClientToScreen(table.hwnd_, &menuPoint);
    SendMessageW(table.hwnd_, WM_CONTEXTMENU, reinterpret_cast<WPARAM>(table.hwnd_),
                 MAKELPARAM(menuPoint.x, menuPoint.y));
    RemoveWindowSubclass(table.hwnd_, inspectMenu, 1);
    check(probe.serial == table.rows()[1].serial, "context menu marks the clicked connection");
    check(!table.menuSerial_, "dismissing the menu clears the connection highlight");
    auto joined = [&](int row, int firstColumn, int lastColumn) {
        std::wstring text;
        for (int column = firstColumn; column <= lastColumn; ++column) {
            if (column > firstColumn) text += L'\t';
            text += ConnectionsWindow::cellText(table.rows()[static_cast<size_t>(row)],
                                                ConnectionsWindow::kColumns[column].key);
        }
        return text;
    };
    int rowY = cellY(1);
    for (int column = 0; column < ConnectionsWindow::kColumnCount; ++column) {
        const auto& entry = ConnectionsWindow::kColumns[column];
        std::wstring expected = ConnectionsWindow::cellText(table.rows()[1], entry.key);
        int left = table.columnLeft(column);
        int right = left + table.columnWidth(column) - 1;
        copied.clear();
        drag(left + 1, rowY, right, rowY);
        check(revealed.empty() && table.selectionValid_ && table.selectionAnchor_.column == column &&
                  table.selectionFocus_.column == column &&
                  table.selectedText() == expected,
              "dragging selects the full text of each connection column without opening Explorer");
        SendMessageW(table.hwnd_, WM_COPY, 0, 0);
        check(copied == expected, "Copy takes text from the selected connection column");
    }
    check(table.cursorAt(table.columnLeft(0) + 2, rowY) == IDC_IBEAM &&
              table.cursorAt(table.columnLeft(3) + table.columnWidth(3) / 2,
                             table.S((ConnectionsWindow::kHeaderTop + ConnectionsWindow::kHeaderBottom) / 2)) == IDC_HAND &&
              table.cursorAt(table.S(4), table.S(ConnectionsWindow::kRowTop - 2)) == IDC_ARROW,
          "connection text uses an I-beam cursor, headers a hand and empty chrome an arrow");

    int rowZeroY = cellY(0);
    auto rightEdge = [&](int column) { return table.columnLeft(column) + table.columnWidth(column) - 1; };
    drag(table.columnLeft(0) + 1, rowZeroY, rightEdge(2), rowZeroY);
    std::wstring expected = joined(0, 0, 2);
    check(table.selectionValid_ && table.selectedText() == expected &&
              table.selectionAnchor_.column == 0 && table.selectionFocus_.column == 2,
          "dragging across columns selects each complete cell separated by tabs");
    copied.clear();
    SendMessageW(table.hwnd_, WM_COPY, 0, 0);
    check(copied == expected, "Copy includes every column in a multi-column selection");

    expected = joined(0, 0, ConnectionsWindow::kColumnCount - 1) + L"\n" +
               joined(1, 0, ConnectionsWindow::kColumnCount - 1);
    drag(table.columnLeft(0) + 1, rowZeroY, rightEdge(ConnectionsWindow::kColumnCount - 1), rowY);
    check(table.selectionValid_ && table.selectedText() == expected,
          "dragging over multiple rows selects rows in reading order with tabs and newlines");
    copied.clear();
    SendMessageW(table.hwnd_, WM_COPY, 0, 0);
    check(copied == expected, "Copy includes all rows and columns of a rectangular drag");

    drag(rightEdge(ConnectionsWindow::kColumnCount - 1), rowY, table.columnLeft(0) + 1, rowZeroY);
    check(table.selectedText() == expected && table.selectionAnchor_.serial == table.rows()[1].serial &&
              table.selectionFocus_.serial == table.rows()[0].serial,
          "dragging backwards produces the same reading-order selection");

    auto interiorX = [&](int column, bool first) {
        const std::wstring text = ConnectionsWindow::cellText(table.rows()[1], ConnectionsWindow::kColumns[column].key);
        int found = -1;
        for (int x = table.columnLeft(column) + 1; x < rightEdge(column); ++x) {
            int offset = table.textIndexAt(table.rows()[1], column, x);
            if (offset > 0 && offset < static_cast<int>(text.size())) {
                found = x;
                if (first) break;
            }
        }
        return found;
    };
    int hostStart = interiorX(0, true);
    int timeEnd = interiorX(5, false);
    int hostOffset = table.textIndexAt(table.rows()[1], 0, hostStart);
    int timeOffset = table.textIndexAt(table.rows()[1], 5, timeEnd);
    std::wstring host = ConnectionsWindow::cellText(table.rows()[1], Sort::Host);
    std::wstring started = ConnectionsWindow::cellText(table.rows()[1], Sort::Started);
    check(hostOffset > 0 && hostOffset < static_cast<int>(host.size()) && timeOffset > 0 &&
              timeOffset < static_cast<int>(started.size()),
          "partial endpoints land inside the first and last cells");
    drag(hostStart, rowY, timeEnd, rowY);
    expected = host.substr(static_cast<size_t>(hostOffset)) + L'\t' + joined(1, 1, 4) + L'\t' +
               started.substr(0, static_cast<size_t>(timeOffset));
    check(table.selectedText() == expected, "partial selection keeps exact first and last text offsets");
    copied.clear();
    SendMessageW(table.hwnd_, WM_COPY, 0, 0);
    check(copied == expected, "Copy preserves partial selection endpoints");

    clickCell(2, 1);
    check(revealed.empty() && !table.selectionValid_, "clicking another cell clears the text selection");
    clickCell(3, 1);
    uint64_t activeSelection = table.rows()[1].serial;
    check(revealed == L"C:\\Program Files\\firefox.exe" && !table.selectionValid_ &&
              table.selectedSerial_ == activeSelection,
          "a plain click still opens the process and clears its selection");
    clickHeader(Sort::Protocol);
    check(table.selectedSerial_ == activeSelection && table.rowIndexFor(activeSelection) >= 0,
          "left-click selection follows its connection when sorting");
    SendMessageW(tabClosed, BM_CLICK, 0, 0);
    clickCell(0, 1);
    uint64_t closedSelection = table.rows()[1].serial;
    check(table.selectedSerial_ == closedSelection, "closed connections can be selected with a left click");
    clickHeader(Sort::Host);
    check(table.selectedSerial_ == closedSelection && table.rowIndexFor(closedSelection) >= 0,
          "closed selection follows its connection when sorting");
    SendMessageW(tabActive, BM_CLICK, 0, 0);
    table.copyText = nullptr;
    table.revealProcess = nullptr;

    struct SortCase {
        Sort column;
        std::vector<int> first, second;
        bool firstDescending;
    };
    const SortCase sortCases[] = {
        {Sort::Started, {1, 3, 0, 2}, {2, 0, 3, 1}, true},
        {Sort::Protocol, {3, 0, 2, 1}, {1, 0, 2, 3}, false},
        {Sort::Process, {0, 2, 1, 3}, {3, 1, 2, 0}, false},
        {Sort::LocalAddress, {0, 1, 2, 3}, {3, 2, 1, 0}, false},
        {Sort::Host, {1, 0, 3, 2}, {2, 3, 0, 1}, false},
        {Sort::TargetAddress, {2, 3, 0, 1}, {1, 0, 3, 2}, false},
        {Sort::Downloaded, {3, 0, 2, 1}, {1, 2, 0, 3}, true},
        {Sort::Uploaded, {1, 3, 0, 2}, {2, 0, 3, 1}, true},
    };
    // Started was exercised above; test the remaining first-click defaults and second-click reversals.
    for (const SortCase& item : sortCases) {
        if (item.column == Sort::Started || item.column == Sort::Process) continue;
        clickHeader(item.column);
        check(table.sort_ == item.column && table.descending_ == item.firstDescending, "first click selects and orients column");
        expectOrder(item.first, "first-click column order");
        clickHeader(item.column);
        check(table.sort_ == item.column && table.descending_ == !item.firstDescending, "second click reverses column");
        expectOrder(item.second, "second-click column order");
    }
    clickHeader(Sort::Started);
    expectOrder({1, 3, 0, 2}, "start time starts descending from another column");
    clickHeader(Sort::Started);
    expectOrder({2, 0, 3, 1}, "start time toggles back to ascending");
    app.updateConnections();
    expectOrder({2, 0, 3, 1}, "refresh keeps the sorted order");

    SetWindowPos(table.hwnd_, nullptr, 0, 0, table.S(1200), table.S(520),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    table.scrollTo(table.hwnd_, 0);
    GetClientRect(table.hwnd_, &area);
    check(columnsFill() && area.right > table.S(900), "wide window expands columns to fill the client width");
    for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) {
        check(table.columnWidth(i) > defaultWidths[i], "wide window gives every column more room");
    }
    SetWindowPos(table.hwnd_, nullptr, 0, 0, table.S(620), table.S(440),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    table.scrollTo(table.hwnd_, 0);
    GetWindowRect(table.hwnd_, &reopened);
    GetClientRect(table.hwnd_, &area);
    check(reopened.right - reopened.left >= table.S(ConnectionsWindow::kMinWindowWidth) && columnsFill(),
          "narrow window keeps every column usable and still fills the client width");
    for (int i = 0; i < ConnectionsWindow::kColumnCount; ++i) {
        check(table.columnWidth(i) > 0 && table.columnWidth(i) < defaultWidths[i],
              "narrow window shrinks every column proportionally");
    }
    check(table.headerAt(table.columnLeft(7) + table.columnWidth(7) - 2,
                         table.S((ConnectionsWindow::kHeaderTop + ConnectionsWindow::kHeaderBottom) / 2)) == 7,
          "last header remains clickable after narrowing");
    SetWindowPos(table.hwnd_, nullptr, 0, 0, table.S(680), table.S(240),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    table.scrollTo(table.hwnd_, 0);
    check(columnsFill() && table.vbarShown_ && table.visibleRows() < static_cast<int>(table.active_.size()),
          "vertical scrollbar appears without taking space from the last column");
    int page = table.visibleRows();
    SendMessageW(table.hwnd_, WM_MOUSEWHEEL, static_cast<WPARAM>(-WHEEL_DELTA << 16), 0);
    check(table.first_ == static_cast<int>(table.active_.size()) - page, "mouse wheel scrolls to the last page");
    SendMessageW(table.hwnd_, WM_VSCROLL, SB_TOP, 0);
    check(table.first_ == 0, "vertical scroll returns to first row");
    SendMessageW(table.hwnd_, WM_KEYDOWN, VK_END, 0);
    check(table.first_ == static_cast<int>(table.active_.size()) - page, "End key scrolls to the last page");
    UpdateWindow(table.hwnd_);
    GetClientRect(table.hwnd_, &area);
    check(table.buffer_.width == area.right && table.buffer_.height == area.bottom,
          "resizing recreates the offscreen buffer at the new client size");
    SetWindowPos(table.hwnd_, nullptr, 0, 0, table.S(700), table.S(430),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    table.scrollTo(table.hwnd_, 0);
    table.close();
    for (uint8_t id = 0; id < std::size(samples); ++id) PicoSessionTest::close(*app.session_, id);
    app.updateConnections();
    check(table.active_.empty() && table.closed_.size() == 6,
          "closed history is updated while the window is hidden");
    table.show(app.hwnd_);
    GetWindowRect(table.hwnd_, &reopened);
    check(reopened.right - reopened.left == table.S(700) && reopened.bottom - reopened.top == table.S(430),
          "connections reopens at the size chosen by the user");
    SendMessageW(GetDlgItem(table.hwnd_, ConnectionsWindow::kTabClosed), BM_CLICK, 0, 0);
    check(table.tab_ == ConnectionsWindow::Tab::Closed && table.rows().size() == 6,
          "closed tab shows history across sessions");
    auto closedOrder = [&] {
        std::vector<int> ids;
        for (size_t i = 0; i < std::min<size_t>(4, table.rows().size()); ++i) ids.push_back(table.rows()[i].id);
        return ids;
    };
    check(!table.descending_ && table.closed_[0].host == "example.com" && table.closed_[1].host == "192.168.1.9" &&
          closedOrder() == std::vector<int>{0, 1, 2, 0}, "closed rows keep the current ascending start-time sort");
    auto closedDeltaIt = std::find_if(table.closed_.begin(), table.closed_.end(),
                                      [](const ActiveConnection& c) { return c.host == "delta.example"; });
    check(closedDeltaIt != table.closed_.end(), "closed row for the completed tunnel is retained");
    if (closedDeltaIt == table.closed_.end()) return 1;
    const auto& closedDelta = *closedDeltaIt;
    check(closedDelta.host == "delta.example" && closedDelta.ip == "8.8.8.8" && closedDelta.port == 80 &&
          closedDelta.protocol == TunnelProtocol::Http && closedDelta.processName == L"curl.exe" &&
          closedDelta.bytesUp == 512 && closedDelta.bytesDown == 1024,
          "closed row retains target, protocol, process and final counters");
    check(std::any_of(table.closed_.begin(), table.closed_.end(),
                      [](const ActiveConnection& c) { return c.host == "example.com" && c.serial > 0; }) &&
          std::any_of(table.closed_.begin(), table.closed_.end(),
                      [](const ActiveConnection& c) { return c.host == "192.168.1.9" && c.serial > 0; }),
          "older closed rows remain after newer tunnels finish");
    UpdateWindow(table.hwnd_);
    clickHeader(Sort::Started);
    check(table.descending_ && closedOrder() == std::vector<int>{1, 3, 0, 2},
          "sorting works on the closed tab");
    std::wstring closedRevealed;
    table.revealProcess = [&](const std::wstring& path) { closedRevealed = path; };
    clickCell(3, 0);
    table.revealProcess = nullptr;
    check(closedRevealed == L"C:\\Program Files\\firefox.exe", "closed process links reveal their file");
    table.close();

    p::value[p::RetryUsb] = 1;
    p::value[p::Retry] = 4;  // 30 seconds, much longer than device arrival debounce.
    app.dropSession(L"simulated loss");
    check(!app.wifiDialog_ && IsWindowEnabled(app.hwnd_), "stale Wi-Fi dialog dismissed");
    auto retryDue = [&] {
        SendMessageW(app.hwnd_, WM_DEVICECHANGE, DBT_DEVICEARRIVAL, 0);
        auto start = GetTickCount64();
        MSG msg{};
        while (GetTickCount64() - start < 1800) {
            // Inspect without dispatching: the timer handler would open a real device.
            if (PeekMessageW(&msg, app.hwnd_, WM_TIMER, WM_TIMER, PM_REMOVE) && msg.wParam == kReconnectTimerId) {
                KillTimer(app.hwnd_, kReconnectTimerId);
                return true;
            }
            Sleep(10);
        }
        return false;
    };
    check(retryDue(), "fast retry on arrival");
    app.session_ = std::make_shared<PicoSession>();
    app.connectClicked();
    check(app.manualOff_ && !retryDue(), "manual disconnect suppresses retry");

    app.groupIndex_ = p::Browser;
    app.setPage(Page::Settings);
    for (int width : {510, 800}) {
        SetWindowPos(app.hwnd_, nullptr, 0, 0, app.S(width + 16), app.S(600), SWP_NOMOVE | SWP_NOZORDER);
        app.layout();
        RECT bounds{}, previous{};
        GetClientRect(app.hwnd_, &bounds);
        for (HWND button : {app.clearHistory_, app.clearCache_, app.action_}) {
            RECT rect{};
            GetWindowRect(button, &rect);
            MapWindowPoints(nullptr, app.hwnd_, reinterpret_cast<POINT*>(&rect), 2);
            check((GetWindowLongW(button, GWL_STYLE) & WS_VISIBLE) && rect.left >= previous.right &&
                  rect.right <= bounds.right && rect.bottom <= bounds.bottom && rect.right > rect.left,
                  "browser cleanup buttons fit on one row");
            previous = rect;
        }
    }
    check(controlText(app.clearHistory_) == L"Clear history" && controlText(app.clearCache_) == L"Clear cache" &&
          controlText(app.action_) == L"Clear all data", "browser cleanup actions");
    app.groupIndex_ = p::Device;
    app.setPage(Page::Settings);
    check(!(GetWindowLongW(app.clearHistory_, GWL_STYLE) & WS_VISIBLE) &&
          !(GetWindowLongW(app.clearCache_, GWL_STYLE) & WS_VISIBLE), "cleanup buttons only on Browser");
    check(controlText(app.settingLabels_[UsbVid]) == L"USB VID (hex)" &&
          controlText(app.settingLabels_[UsbPid]) == L"USB PID (hex)" &&
          controlText(app.settingLabels_[Manufacturer]) == L"Manufacturer", "Pico USB fields");
    auto top = [&](HWND control) {
        RECT r{};
        GetWindowRect(control, &r);
        return r.top;
    };
    auto checkLayout = [&](int width, int height, const char* layoutName) {
        SetWindowPos(app.hwnd_, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        app.layout();
        RECT client{};
        GetClientRect(app.hwnd_, &client);
        bool ok = client.right > 0 && client.bottom > 0;
        std::vector<std::pair<const char*, RECT>> placed;
        auto add = [&](const char* name, HWND control) {
            RECT r{};
            if (!GetWindowRect(control, &r) || !MapWindowPoints(nullptr, app.hwnd_, reinterpret_cast<POINT*>(&r), 2)) {
                ok = false;
                return;
            }
            placed.emplace_back(name, r);
        };
        for (int i = 0; i < FieldCount; ++i) {
            if (app.settingLabels_[i]) add("label", app.settingLabels_[i]);
            RECT r{};
            if (!GetWindowRect(app.inputs_[i], &r)) {
                ok = false;
                continue;
            }
            MapWindowPoints(nullptr, app.hwnd_, reinterpret_cast<POINT*>(&r), 2);
            if (!settingEdit(i) && !settingCheckbox(i)) r.bottom = r.top + app.comboClosedHeight_;
            placed.emplace_back("input", r);
        }
        add("save", app.picoSaveButton_);
        add("message", app.picoMessageLabel_);
        for (size_t i = 0; i < placed.size(); ++i) {
            const RECT& r = placed[i].second;
            ok = ok && r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
                 r.right <= client.right && r.bottom <= client.bottom;
            for (size_t j = 0; j < i; ++j) {
                const RECT& other = placed[j].second;
                ok = ok && (r.right <= other.left || other.right <= r.left ||
                            r.bottom <= other.top || other.bottom <= r.top);
            }
        }
        if (!ok) {
            std::fprintf(stderr, "%s: client %ldx%ld\n", layoutName, client.right, client.bottom);
            for (const auto& [name, r] : placed) {
                std::fprintf(stderr, "  %s: %ld,%ld-%ld,%ld\n", name, r.left, r.top, r.right, r.bottom);
            }
        }
        check(ok, layoutName);
    };
    checkLayout(app.S(523), app.S(498), "Pico settings compact layout");
    check(top(app.inputs_[UsbVid]) == top(app.inputs_[UsbPid]) &&
          top(app.settingLabels_[UsbVid]) < top(app.inputs_[Manufacturer]) &&
          top(app.inputs_[Manufacturer]) < top(app.inputs_[Profile]) &&
          top(app.inputs_[Profile]) < top(app.inputs_[Tunnels]), "Pico field rows");
    const auto language = p::language;
    p::language = p::Simplified;
    app.layout();
    RECT label{};
    GetWindowRect(app.settingLabels_[UsbVid], &label);
    check(label.right - label.left == app.S(132), "Chinese label width");
    p::language = language;
    checkLayout(app.S(800), app.S(600), "Pico settings wide layout");
    check(top(app.settingLabels_[Manufacturer]) < top(app.inputs_[Manufacturer]) &&
          top(app.inputs_[Manufacturer]) < top(app.inputs_[Profile]), "Pico wide field rows");
    app.groupIndex_ = p::General;
    app.setPage(Page::Home);
    app.requestExit();
    std::puts("Window DPI, settings layout, connection table and USB recovery checks passed.");
    return 0;
}
}

int main() {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&controls);
    App app(GetModuleHandleW(nullptr));
    return runWindowChecks(app);
}
