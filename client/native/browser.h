#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// Owns one optional WebView2 browser window. The WebView2 SDK stays hidden in browser.cpp.
class BrowserWindow {
public:
    static constexpr UINT ClosedMessage = WM_APP + 20;
    static constexpr UINT ClearedMessage = WM_APP + 21;
    using Log = std::function<void(const std::wstring&)>;

    BrowserWindow(HINSTANCE instance, Log log);
    ~BrowserWindow();
    BrowserWindow(const BrowserWindow&) = delete;
    BrowserWindow& operator=(const BrowserWindow&) = delete;

    bool open(HWND owner, const std::wstring& proxyHost, uint16_t proxyPort);
    void clearData();
    void close();
    bool isOpen() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A small standalone WebView2 window for the embedded notices page; it does not use the Pico proxy.
class DocumentWindow {
public:
    explicit DocumentWindow(HINSTANCE instance);
    ~DocumentWindow();
    DocumentWindow(const DocumentWindow&) = delete;
    DocumentWindow& operator=(const DocumentWindow&) = delete;

    bool openNotices(HWND owner);
    void close();
    bool visible() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
