#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <unordered_map>

namespace prefs {
inline std::wstring root, file;
inline bool portable = false, failed = false;
inline constexpr wchar_t kBlankPage[] = L"about:blank";
enum UiLanguage { English, Simplified, Traditional, Automatic };
inline UiLanguage language = English;
inline UiLanguage resolveLanguage(int choice, LANGID system) {
    if (choice != Automatic) return static_cast<UiLanguage>(choice);
    if (PRIMARYLANGID(system) != LANG_CHINESE) return English;
    switch (SUBLANGID(system)) {
        case SUBLANG_CHINESE_TRADITIONAL:
        case SUBLANG_CHINESE_HONGKONG:
        case SUBLANG_CHINESE_MACAU:
            return Traditional;
        default:
            return Simplified;
    }
}
inline const wchar_t* tr(const wchar_t* en, const wchar_t* zh) {
    if (language == English) return en;
    if (language == Simplified) return zh;
    // Only UI literals are converted. Keep their addresses stable for Win32 controls.
    static std::unordered_map<const wchar_t*, std::wstring> translations;
    auto [it, added] = translations.try_emplace(zh);
    if (added) {
        auto& text = it->second;
        int length = static_cast<int>(wcslen(zh));
        text.resize(length);
        if (!LCMapStringEx(L"zh-TW", LCMAP_TRADITIONAL_CHINESE, zh, length, text.data(), length, nullptr, nullptr, 0))
            text = zh;
    }
    return it->second.c_str();
}
inline std::wstring read(const wchar_t* key, const wchar_t* fallback = L"", const wchar_t* section = L"Application") {
    wchar_t value[2049]{};
    GetPrivateProfileStringW(section, key, fallback, value, 2049, file.c_str());
    return value;
}
inline bool write(const wchar_t* key, const std::wstring& value, const wchar_t* section = L"Application") {
    bool ok = WritePrivateProfileStringW(section, key, value.c_str(), file.c_str()) != FALSE;
    failed |= !ok;
    return ok;
}
inline int number(const wchar_t* key, int fallback, int low, int high, const wchar_t* section = L"Application") {
    auto s = read(key, L"", section);
    wchar_t* end = nullptr;
    auto n = wcstol(s.c_str(), &end, 10);
    return s.empty() || *end || n < low || n > high ? fallback : n;
}
enum Group { General, Connection, Proxy, Traffic, Browser, Activity, Device };
enum Field { Minimized, CloseTray, Remember, Top, Theme, Language, AutoUsb, RetryUsb, AutoProxy, Restore,
             Retry, Preferred, Limit, ConnectTime, Idle, Lan, Unit, Interval, Duration, Graph, TraySpeed,
             HomeUrl, Private, BrowserSize, ClearExit, Level, Lines, Timestamp, Follow, Disk, Count };
struct Option {
    Group group;
    const wchar_t *key, *en, *zh;
    int initial = 0;
    const wchar_t* choices = nullptr;
};
inline constexpr Option options[Count] = {
    {General,L"Minimized",L"Start minimized",L"启动时隐藏到托盘"},
    {General,L"CloseToTray",L"Close to tray",L"关闭时驻留托盘",1},
    {General,L"Remember",L"Remember window",L"记住窗口位置和大小",1},
    {General,L"Top",L"Always on top",L"窗口置顶"},
    {General,L"Theme",L"Theme",L"外观",0,L"System|Light|Dark"},
    {General,L"Language",L"Language",L"语言",Automatic,L"English|简体中文|繁體中文|Auto"},
    {Connection,L"AutoUsb",L"Connect Pico at startup",L"启动时连接 Pico",1},
    {Connection,L"RetryUsb",L"Reconnect on USB insertion",L"USB 插入时重连",1},
    {Connection,L"AutoProxy",L"Start proxy on Wi-Fi",L"联网后启动代理"},
    {Connection,L"Restore",L"Restore interrupted proxy",L"意外断开后恢复代理",1},
    {Connection,L"Retry",L"Retry interval",L"重试间隔",1,L"1 s|3 s|5 s|10 s|30 s"},
    {Connection,L"Preferred",L"Preferred port",L"首选串口",0,L""},
    {Proxy,L"ClientLimit",L"Client limit",L"并发上限",0,L"Auto|8|16|32|64|128"},
    {Proxy,L"ConnectTimeout",L"TCP open",L"连接超时",0,L"Auto|5 s|10 s|15 s|30 s|60 s"},
    {Proxy,L"IdleTimeout",L"Idle timeout",L"空闲超时",0,L"Off|60 s|120 s|300 s|600 s"},
    {Proxy,L"LAN",L"Listen on all interfaces",L"监听所有网卡"},
    {Traffic,L"Unit",L"Speed unit",L"速度单位",0,L"Auto|KB/s|MB/s|Mbps|B/s"},
    {Traffic,L"Interval",L"Refresh",L"刷新间隔",1,L"250 ms|500 ms|1000 ms|2000 ms"},
    {Traffic,L"Duration",L"History",L"图表时长",0,L"30 s|60 s|120 s"},
    {Traffic,L"Graph",L"Show graphs",L"显示曲线",1},
    {Traffic,L"TraySpeed",L"Show speed in tray tooltip",L"托盘提示显示网速",1},
    {Browser,L"Homepage",L"Homepage",L"主页",0,L""},
    {Browser,L"Private",L"InPrivate browsing",L"隐私浏览"},
    {Browser,L"BrowserSize",L"Remember browser size",L"记住浏览器大小",1},
    {Browser,L"ClearExit",L"Clear data on browser close",L"关闭浏览器时清理数据"},
    {Activity,L"Level",L"Log level",L"日志级别",1,L"Errors|Normal|Debug"},
    {Activity,L"Lines",L"Max entries",L"日志条数",1,L"100|500|1000|2000"},
    {Activity,L"Timestamp",L"Timestamps",L"时间戳",1},
    {Activity,L"Follow",L"Auto-scroll",L"自动滚动",1},
    {Activity,L"Disk",L"Save activity to disk",L"保存日志到磁盘"}
};
inline int value[Count]{};
inline std::wstring homepage, preferred;
inline int interval() { return 250 << value[Interval]; }
inline int samples() { return (30000 << value[Duration]) / interval(); }
inline bool validUrl(const std::wstring& url) {
    if (url == kBlankPage) return true;
    size_t start = url.starts_with(L"https://") ? 8 : url.starts_with(L"http://") ? 7 : 0;
    return start && start < url.size() && url.find_first_of(L" \t\r\n\\@") == url.npos && url.find_first_of(L"/?#", start) != start;
}
inline void init() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    root = path;
    root.resize(root.find_last_of(L"\\"));
    portable = GetFileAttributesW((root + L"\\config.ini").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!portable) {
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
        if (!n || n >= MAX_PATH) { failed = true; root += L"\\PicoWisp"; }
        else root = std::wstring(path) + L"\\PicoWisp";
        CreateDirectoryW(root.c_str(), nullptr);
    }
    file = root + L"\\config.ini";
    // Profile APIs only preserve Unicode values when the INI starts with a UTF-16 BOM.
    HANDLE ini = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (ini != INVALID_HANDLE_VALUE) {
        if (GetFileSize(ini, nullptr) == 0) {
            DWORD written = 0;
            failed = !WriteFile(ini, L"\xFEFF", sizeof(wchar_t), &written, nullptr);
        }
        CloseHandle(ini);
    } else failed = true;
    for (int i = 0; i < Count; ++i) {
        auto& o = options[i];
        int maxIndex = o.choices ? static_cast<int>(std::count(o.choices, o.choices + wcslen(o.choices), L'|')) : 1;
        value[i] = number(o.key, o.initial, 0, maxIndex);
    }
    language = resolveLanguage(value[Language], GetUserDefaultUILanguage());
    homepage = read(L"Homepage", kBlankPage);
    if (!validUrl(homepage)) homepage = kBlankPage;
    preferred = read(L"Preferred");
}
} // namespace prefs
