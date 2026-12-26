#pragma once

#include "streams.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>

namespace pw {

// Inspects the clear bytes of a CONNECT tunnel before they reach the application.
class ProtocolSniffer {
public:
    ProtocolSniffer(uint16_t port, bool fromServer) : port_(port), fromServer_(fromServer) {}

    void feed(const uint8_t* data, size_t length, ConnectionActivity& activity) {
        if (done_ || length == 0) return;
        size_t copy = std::min(length, sizeof(buffer_) - size_);
        std::memcpy(buffer_ + size_, data, copy);
        size_ += copy;
        auto detected = detect();
        if (!detected) return;
        done_ = true;
        TunnelProtocol current = activity.protocol.load(std::memory_order_relaxed);
        while (current == TunnelProtocol::Unknown || current == TunnelProtocol::Tcp) {
            if (activity.protocol.compare_exchange_weak(current, *detected, std::memory_order_relaxed)) break;
        }
    }

private:
    bool begins(const char* prefix) const {
        size_t length = std::strlen(prefix);
        return size_ >= length && std::memcmp(buffer_, prefix, length) == 0;
    }

    std::optional<TunnelProtocol> detect() const {
        if (size_ >= 3 && buffer_[0] >= 0x14 && buffer_[0] <= 0x17 &&
            buffer_[1] == 0x03 && buffer_[2] <= 0x04) {
            return port_ == 443 || port_ == 8443 ? TunnelProtocol::Https : TunnelProtocol::Tls;
        }
        if (begins("SSH-")) return TunnelProtocol::Ssh;
        if (fromServer_ && begins("HTTP/")) return TunnelProtocol::Http;
        if (begins("GET ") || begins("POST ") || begins("HEAD ") || begins("PUT ") ||
            begins("DELETE ") || begins("OPTIONS ") || begins("PATCH ") || begins("TRACE ") ||
            begins("CONNECT ")) {
            return TunnelProtocol::Http;
        }
        if ((port_ == 25 || port_ == 587 || port_ == 2525) &&
            (begins("220 ") || begins("220-") || begins("EHLO ") || begins("HELO "))) {
            return TunnelProtocol::Smtp;
        }
        if (port_ == 21 && (begins("220 ") || begins("220-") || begins("USER "))) {
            return TunnelProtocol::Ftp;
        }
        if (port_ == 110 && (begins("+OK") || begins("USER ") || begins("CAPA"))) {
            return TunnelProtocol::Pop3;
        }
        if (port_ == 143 && (begins("* OK") || begins("A001 ") || begins("a001 "))) {
            return TunnelProtocol::Imap;
        }
        if (port_ == 1883 && size_ >= 2 && buffer_[0] == 0x10) return TunnelProtocol::Mqtt;
        if (port_ == 53 && size_ >= 4) {
            unsigned dnsLength = (static_cast<unsigned>(buffer_[0]) << 8) | buffer_[1];
            if (dnsLength >= 12) return TunnelProtocol::Dns;
        }
        if (size_ < sizeof(buffer_)) return std::nullopt;
        return TunnelProtocol::Tcp;
    }

    uint16_t port_;
    bool fromServer_;
    bool done_ = false;
    uint8_t buffer_[64]{};
    size_t size_ = 0;
};

}  // namespace pw
