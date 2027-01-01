#pragma once

#include <cstdint>
#include <cwchar>
#include <cstring>
#include "../../shared/perf.h"
#include "../../shared/settings.h"
#include <cstddef>
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pw {

inline uint64_t lastSampleStamp(const std::wstring& csv) {
    if (csv.size() < 2) return 0;
    auto last = csv.rfind(L'\n', csv.size() - 2);
    return std::wcstoull(csv.c_str() + (last == csv.npos ? 0 : last + 1), nullptr, 10);
}

struct BufferPeaks {
    bool sampled = false;
    uint32_t rings = 0, queueBytes = 0;
};

inline std::wstring perfRow(const std::vector<uint8_t>& payload, BufferPeaks* peaks = nullptr) {
    uint32_t fields[PW_PERF_COUNT];
    if (payload.size() != sizeof(fields)) return {};
    std::memcpy(fields, payload.data(), payload.size());
    if (!fields[PW_span_ms]) return {};
    if (peaks) {
        peaks->sampled = true;
        peaks->rings = std::max(peaks->rings, fields[PW_rings_peak]);
        peaks->queueBytes = std::max(peaks->queueBytes, fields[PW_queue_peak_B]);
    }
    std::wstring row;
    for (uint32_t field : fields) row += L"," + std::to_wstring(field);
    return row;
}

constexpr uint8_t kProtocolVersion = 2;
constexpr size_t kDownloadWindow = 32768;
constexpr size_t kHeaderSize = 6;
constexpr size_t kOverhead = kHeaderSize + 2;
constexpr size_t kMaxPayload = 1024;
constexpr size_t kMaxTcpData = kMaxPayload - 1;
constexpr int kDefaultMaxConnections = 128;
constexpr int kMinMaxConnections = 1;
constexpr uint8_t kSettingsSchema = PW_SETTINGS_SCHEMA;
constexpr uint32_t kCommandTimeoutMs = 10000;
constexpr uint32_t kScanTimeoutMs = 30000;
constexpr uint32_t kHelloTimeoutMs = 5000;

enum class MessageType : uint8_t {
    Hello = 0x01,
    GetStatus = 0x02,
    WifiScan = 0x03,
    WifiConnect = 0x04,
    WifiDisconnect = 0x05,
    TcpOpen = 0x06,
    TcpDataIn = 0x07,
    TcpClose = 0x08,
    SetSettings = 0x09,
    Bootsel = 0x0A,
    TcpConsumed = 0x0B,
    TcpFin = 0x0C,

    HelloReply = 0x81,
    Status = 0x82,
    ScanResult = 0x83,
    ScanDone = 0x84,
    CmdResult = 0x85,
    TcpOpened = 0x86,
    TcpDataOut = 0x87,
    TcpCredit = 0x88,
    TcpClosed = 0x89,
    Settings = 0x8A,
    Perf = 0x8B,
    DeviceInfo = 0x8D,
    OpenTiming = 0x8E,
    Health = 0x8F,
    Profiles = 0x90,
    TcpTarget = 0x91,
};

static_assert(sizeof(pw_open_timing_t) == 16);
inline bool decodeOpenTiming(const std::vector<uint8_t>& p, pw_open_timing_t& out) {
    if (p.size() != sizeof(out)) return false;
    std::memcpy(&out, p.data(), sizeof(out));
    return true;
}

struct PicoSettings {
    device_settings_t values = pw_defaults();
};

static_assert(sizeof(device_settings_t) == 95 && offsetof(device_settings_t, vid) == 29 &&
              offsetof(device_settings_t, manufacturer) == 31);

inline bool decodeSettings(const uint8_t* bytes, size_t size, PicoSettings& out) {
    if (size != 1 + sizeof(device_settings_t) || bytes[0] != kSettingsSchema) return false;
    device_settings_t next;
    std::memcpy(&next, bytes + 1, sizeof(next));
    if (!pw_settings_valid(&next)) return false;
    out = {next};
    return true;
}

inline std::wstring usbManufacturerText(const device_settings_t& values) {
    std::wstring text(pw_manufacturer_length(&values), L'\0');
    for (size_t i = 0; i < text.size(); ++i) {
        text[i] = static_cast<wchar_t>(values.manufacturer[2 * i] | (values.manufacturer[2 * i + 1] << 8));
    }
    return text;
}

inline bool setUsbManufacturer(device_settings_t& values, std::wstring_view text) {
    if (text.empty() || text.size() > PW_USB_MANUFACTURER_UNITS) return false;
    std::memset(values.manufacturer, 0, sizeof(values.manufacturer));
    for (size_t i = 0; i < text.size(); ++i) {
        values.manufacturer[2 * i] = static_cast<uint8_t>(text[i] & 0xFF);
        values.manufacturer[2 * i + 1] = static_cast<uint8_t>(static_cast<uint16_t>(text[i]) >> 8);
    }
    return pw_manufacturer_valid(&values);
}

inline std::vector<uint8_t> encodeSettings(const device_settings_t& values, bool forget) {
    std::vector<uint8_t> bytes(sizeof(values) + 2);
    bytes[0] = kSettingsSchema;
    std::memcpy(bytes.data() + 1, &values, sizeof(values));
    bytes.back() = forget ? 1 : 0;
    return bytes;
}

inline std::vector<uint8_t> encodeWifiConnect(const std::string& ssid, const std::string& password,
                                              bool requireSaved, int slot) {
    if (slot < 0 || slot >= static_cast<int>(PW_PROFILE_COUNT)) return {};
    std::vector<uint8_t> payload(2 + ssid.size() + password.size());
    payload[0] = static_cast<uint8_t>(ssid.size());
    payload[1] = requireSaved && password.empty() ? PW_USE_SAVED_KEY : static_cast<uint8_t>(password.size());
    std::copy(ssid.begin(), ssid.end(), payload.begin() + 2);
    std::copy(password.begin(), password.end(), payload.begin() + 2 + static_cast<ptrdiff_t>(ssid.size()));
    payload.push_back(static_cast<uint8_t>(slot));
    return payload;
}

enum class CloseReason : uint8_t {
    Normal = 0,
    Timeout = 1,
    Dns = 2,
    Connect = 3,
    Memory = 4,
    NoWifi = 5,
    Invalid = 6,
    SendFailed = 7,
    RxOverflow = 8,
    Aborted = 9,
    Protocol = 10,
};

enum class WifiState : uint8_t {
    Unconfigured = 0,
    Disconnected = 1,
    Connecting = 2,
    Connected = 3,
    Failed = 4,
};

enum class WifiError : uint8_t {
    None = 0,
    Auth = 1,
    NotFound = 2,
    Timeout = 3,
    Driver = 4,
    Flash = 5,
};

enum class WifiResult : uint8_t {
    Ok = 0,
    Invalid = 1,
    Busy = 2,
    Flash = 3,
    Driver = 4,
};

struct WifiNetwork {
    std::string ssid;
    int rssi = 0;
    int authMode = 0;
    int channel = 0;
    bool saved = false;
};

struct DeviceHealth {
    uint32_t capacity, used, peak, failures, watchdog;
};

inline DeviceHealth decodeHealth(const std::vector<uint8_t>& p) {
    DeviceHealth h{};
    if (p.size() != sizeof(h)) return {};
    std::memcpy(&h, p.data(), sizeof(h));
    if (h.used > h.peak || h.peak > h.capacity || h.watchdog > 1) return {};
    return h;
}

struct DeviceInfo {
    uint32_t uptime = 0;
    uint32_t ringBytes = 0;
    uint8_t ringCount = 0;
    BufferPeaks peaks;
    std::string version;
    DeviceHealth health{};
    std::vector<std::string> profiles{};
};

inline std::vector<std::string> decodeProfiles(const std::vector<uint8_t>& bytes) {
    std::vector<std::string> names;
    size_t pos = 0;
    for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
        if (pos >= bytes.size()) return {};
        size_t len = bytes[pos++];
        if (len > 32 || len > bytes.size() - pos) return {};
        names.emplace_back(bytes.begin() + pos, bytes.begin() + pos + len);
        pos += len;
    }
    if (pos != bytes.size()) return {};
    return names;
}

inline DeviceInfo decodeDeviceInfo(const std::vector<uint8_t>& p) {
    if (p.size() < 8 || p.size() > 39 || !p[4] ||
        !std::all_of(p.begin() + 7, p.end(), [](uint8_t ch) { return ch >= 33 && ch <= 126; })) return {};
    uint32_t seconds = p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24);
    return {seconds, uint32_t(p[4]) * (p[5] | (p[6] << 8)), p[4], {}, std::string(p.begin() + 7, p.end())};
}

struct PicoStatus {
    WifiState state = WifiState::Unconfigured;
    WifiError error = WifiError::None;
    int rssi = 0;
    std::string ssid;
    std::string ip;

    bool isConnected() const { return state == WifiState::Connected; }
};

struct TcpTargetInfo {
    uint8_t id = 0;
    std::string ip;
    uint16_t port = 0;
};

inline uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline std::optional<TcpTargetInfo> decodeTcpTarget(const std::vector<uint8_t>& p) {
    if (p.size() != 7) return std::nullopt;
    return TcpTargetInfo{p[0], std::to_string(p[1]) + "." + std::to_string(p[2]) + "." +
                                   std::to_string(p[3]) + "." + std::to_string(p[4]), readLE16(p.data() + 5)};
}

inline bool decodeNetwork(const uint8_t* p, size_t size, WifiNetwork& network) {
    if (size < 5 || !p[0] || p[0] > 32) return false;
    size_t end = 5 + p[0];
    if (size != end + 1 || p[end] > 1) return false;
    network.ssid.assign(reinterpret_cast<const char*>(p + 5), p[0]);
    network.authMode = p[1];
    network.channel = p[2];
    network.rssi = static_cast<int16_t>(readLE16(p + 3));
    network.saved = network.authMode && p[end];
    return true;
}

inline void writeLE16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value & 0xFFu);
    p[1] = static_cast<uint8_t>(value >> 8);
}

inline uint16_t crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(static_cast<uint16_t>(data[i]) << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000u) != 0
                      ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                      : static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

// Back up only settings, never the erase flag or Wi-Fi credentials.
inline std::vector<uint8_t> settingsBackup(const device_settings_t& values) {
    auto bytes = encodeSettings(values, false);
    bytes.pop_back();
    bytes.insert(bytes.begin(), {'P', 'W', 'S', 'B'});
    uint16_t check = crc16(bytes.data(), bytes.size());
    bytes.resize(bytes.size() + 2);
    writeLE16(bytes.data() + bytes.size() - 2, check);
    return bytes;
}

inline bool readSettingsBackup(const std::vector<uint8_t>& bytes, PicoSettings& out) {
    if (bytes.size() < 6 || std::memcmp(bytes.data(), "PWSB", 4) ||
        crc16(bytes.data(), bytes.size() - 2) != readLE16(bytes.data() + bytes.size() - 2)) return false;
    return decodeSettings(bytes.data() + 4, bytes.size() - 6, out);
}

inline void appendFrame(std::vector<uint8_t>& bytes, MessageType type, const uint8_t* payload,
                        size_t length, int stream = -1) {
    size_t count = length + (stream >= 0 ? 1 : 0);
    size_t offset = bytes.size();
    bytes.resize(offset + kOverhead + count);
    auto* frame = bytes.data() + offset;
    frame[0] = 0xA5;
    frame[1] = 0x5A;
    frame[2] = kProtocolVersion;
    frame[3] = static_cast<uint8_t>(type);
    writeLE16(frame + 4, static_cast<uint16_t>(count));
    auto* dst = frame + kHeaderSize;
    if (stream >= 0) *dst++ = static_cast<uint8_t>(stream);
    if (length) std::memcpy(dst, payload, length);
    writeLE16(frame + kHeaderSize + count, crc16(frame + 2, 4 + count));
}

inline std::vector<uint8_t> encodeFrame(MessageType type, const uint8_t* payload = nullptr, size_t length = 0) {
    std::vector<uint8_t> frame;
    appendFrame(frame, type, payload, length);
    return frame;
}

// Bound serial lock occupancy when multiple streams have pending data.
constexpr size_t uploadBurst(unsigned writers, size_t payload) {
    return (writers > 1 ? 2 : 5) * payload;
}

inline std::vector<uint8_t> encodeTcpBatch(int stream, const uint8_t* data, size_t size, size_t maxData) {
    std::vector<uint8_t> bytes;
    if (!maxData || maxData > kMaxTcpData) return bytes;
    bytes.reserve(size + ((size + maxData - 1) / maxData) * (kOverhead + 1));
    while (size) {
        size_t part = std::min(size, maxData);
        appendFrame(bytes, MessageType::TcpDataIn, data, part, stream);
        data += part;
        size -= part;
    }
    return bytes;
}

class FrameDecoder {
public:
    template <class F>
    void feed(const uint8_t* data, size_t len, F&& onFrame) {
        buffer_.insert(buffer_.end(), data, data + len);
        for (;;) {
            int start = findHeader();
            if (start < 0) {
                if (!buffer_.empty() && buffer_.back() == 0xA5) {
                    uint8_t last = buffer_.back();
                    buffer_.clear();
                    buffer_.push_back(last);
                } else {
                    buffer_.clear();
                }
                return;
            }
            if (start > 0) {
                buffer_.erase(buffer_.begin(), buffer_.begin() + start);
            }
            if (buffer_.size() < kHeaderSize) return;
            if (buffer_[2] != kProtocolVersion) {
                buffer_.erase(buffer_.begin());
                continue;
            }
            size_t payloadLength = static_cast<size_t>(buffer_[4] | (buffer_[5] << 8));
            if (payloadLength > kMaxPayload) {
                buffer_.erase(buffer_.begin());
                continue;
            }
            size_t total = kOverhead + payloadLength;
            if (buffer_.size() < total) return;
            uint16_t expected = readLE16(buffer_.data() + kHeaderSize + payloadLength);
            uint16_t actual = crc16(buffer_.data() + 2, 4 + payloadLength);
            if (expected != actual) {
                buffer_.erase(buffer_.begin());
                continue;
            }
            MessageType type = static_cast<MessageType>(buffer_[3]);
            std::vector<uint8_t> payload(buffer_.begin() + static_cast<ptrdiff_t>(kHeaderSize),
                                         buffer_.begin() + static_cast<ptrdiff_t>(kHeaderSize + payloadLength));
            buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<ptrdiff_t>(total));
            onFrame(type, payload);
        }
    }

private:
    int findHeader() const {
        for (size_t i = 0; i + 1 < buffer_.size(); ++i) {
            if (buffer_[i] == 0xA5 && buffer_[i + 1] == 0x5A) return static_cast<int>(i);
        }
        return -1;
    }

    std::vector<uint8_t> buffer_;
};

inline const wchar_t* wifiResultText(WifiResult result) {
    switch (result) {
        case WifiResult::Invalid: return L"Invalid network name or password";
        case WifiResult::Busy: return L"Wi-Fi is busy scanning or connecting";
        case WifiResult::Flash: return L"Could not save credentials to flash";
        case WifiResult::Driver: return L"Wi-Fi driver error";
        default: return L"Operation failed";
    }
}

inline const wchar_t* closeReasonName(CloseReason reason) {
    switch (reason) {
        case CloseReason::Normal: return L"Normal";
        case CloseReason::Timeout: return L"Timeout";
        case CloseReason::Dns: return L"Dns";
        case CloseReason::Connect: return L"Connect";
        case CloseReason::Memory: return L"Memory";
        case CloseReason::NoWifi: return L"NoWifi";
        case CloseReason::Invalid: return L"Invalid";
        case CloseReason::SendFailed: return L"SendFailed";
        case CloseReason::RxOverflow: return L"RxOverflow";
        case CloseReason::Aborted: return L"Aborted";
        case CloseReason::Protocol: return L"Protocol";
        default: return L"Unknown";
    }
}

}  // namespace pw
