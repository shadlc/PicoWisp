#pragma once

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "protocol.h"

namespace pw {

inline std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int count = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), count);
    return result;
}

inline std::string wideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    int count = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                    nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), count, nullptr, nullptr);
    return result;
}

inline std::wstring winErrorText(DWORD code) {
    if (code == 0) return L"Unknown error";
    wchar_t* buffer = nullptr;
    DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                      FORMAT_MESSAGE_IGNORE_INSERTS,
                                  nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring message;
    if (length != 0 && buffer != nullptr) {
        message.assign(buffer, length);
        LocalFree(buffer);
    }
    while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n')) message.pop_back();
    return message.empty() ? (L"System error " + std::to_wstring(code)) : message;
}

inline std::wstring closeReasonError(CloseReason reason) {
    return L"TCP connection closed (" + std::wstring(closeReasonName(reason)) + L")";
}

enum class TunnelProtocol : uint8_t {
    Unknown, Http, Tcp, Https, Tls, Ssh, Dns, Smtp, Ftp, Pop3, Imap, Mqtt
};

inline const wchar_t* tunnelProtocolName(TunnelProtocol protocol) {
    switch (protocol) {
        case TunnelProtocol::Http: return L"HTTP";
        case TunnelProtocol::Tcp: return L"TCP";
        case TunnelProtocol::Https: return L"HTTPS";
        case TunnelProtocol::Tls: return L"TLS";
        case TunnelProtocol::Ssh: return L"SSH";
        case TunnelProtocol::Dns: return L"DNS";
        case TunnelProtocol::Smtp: return L"SMTP";
        case TunnelProtocol::Ftp: return L"FTP";
        case TunnelProtocol::Pop3: return L"POP3";
        case TunnelProtocol::Imap: return L"IMAP";
        case TunnelProtocol::Mqtt: return L"MQTT";
        default: return L"\u2014";
    }
}

// Immutable client details plus counters shared by the proxy and the connections window.
struct ConnectionActivity {
    // The relay publishes a detected application protocol while the UI snapshots it.
    std::atomic<bool> closeRequested{false};
    std::atomic<TunnelProtocol> protocol{TunnelProtocol::Unknown};
    std::wstring localAddress;
    std::wstring processName;
    std::wstring processPath;
    std::chrono::system_clock::time_point startedAt{};
    std::atomic<uint64_t> bytesUp{0};
    std::atomic<uint64_t> bytesDown{0};
};

class IByteStream {
public:
    virtual ~IByteStream() = default;
    // Returns >0 bytes, 0 on normal end, -1 on error (reason in error).
    virtual int read(uint8_t* buffer, int length, CloseReason* error) = 0;
    virtual bool write(const uint8_t* data, size_t length, CloseReason* error) = 0;
    virtual void finishUpload() = 0;
    virtual void close() = 0;
    // Wakes blocked readers/writers without sending a close frame; used by proxy stop.
    virtual void cancel() = 0;
};

class ITunnelConnector {
public:
    virtual ~ITunnelConnector() = default;
    virtual std::shared_ptr<IByteStream> connect(const std::string& host, uint16_t port,
                                                  CloseReason* error,
                                                  const std::atomic<bool>* cancel) = 0;
    virtual void attachActivity(const IByteStream*, std::shared_ptr<ConnectionActivity>) = 0;
};

}  // namespace pw
