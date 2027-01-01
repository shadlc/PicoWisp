#include <winsock2.h>
#include <ws2tcpip.h>

#include "protocol.h"
#include "proxy.h"
#include "session.h"
#include "preferences.h"
#include "address_history.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace pw;

namespace pw {
struct PicoSessionTest {
    static void feed(PicoSession& session, MessageType type, const std::vector<uint8_t>& payload) {
        session.processFrame(type, payload);
    }

    static bool helloDone(const PicoSession& session) { return session.helloDone_; }
    static bool helloOk(const PicoSession& session) { return session.helloOk_; }
};
}  // namespace pw

namespace {

int g_failed = 0;
int g_checks = 0;

void check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failed;
        std::cout << "  FAIL line " << line << ": " << expression << "\n";
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)

class MemoryStream final : public IByteStream {
public:
    explicit MemoryStream(std::string response) : response_(std::move(response)) {}

    int read(uint8_t* buffer, int length, CloseReason* error) override {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&] { return closed_ || !written_.empty(); });
        if (closed_) {
            *error = CloseReason::Aborted;
            return -1;
        }
        if (offset_ >= response_.size()) {
            *error = CloseReason::Normal;
            return 0;
        }
        size_t count = std::min(static_cast<size_t>(length), response_.size() - offset_);
        std::memcpy(buffer, response_.data() + offset_, count);
        offset_ += count;
        return static_cast<int>(count);
    }

    bool write(const uint8_t* data, size_t length, CloseReason* error) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) {
            *error = CloseReason::Aborted;
            return false;
        }
        written_.append(reinterpret_cast<const char*>(data), length);
        cv_.notify_all();
        return true;
    }

    void finishUpload() override {}

    void close() override {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
        cv_.notify_all();
    }

    void cancel() override {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
        cv_.notify_all();
    }

    std::string written() const {
        std::lock_guard<std::mutex> lock(mu_);
        return written_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::string response_;
    size_t offset_ = 0;
    std::string written_;
    bool closed_ = false;
};

class PipeStream final : public IByteStream {
public:
    bool blockWrites = false;
    bool waitClosed(int ms) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return proxyClosed_; });
    }
    int read(uint8_t* buffer, int length, CloseReason* error) override {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&] {
            return !toProxy_.empty() || serverClosed_ || proxyClosed_ || cancelled_;
        });
        if (cancelled_ || proxyClosed_) {
            *error = CloseReason::Aborted;
            return -1;
        }
        if (!toProxy_.empty()) {
            int count = 0;
            while (count < length && !toProxy_.empty()) {
                buffer[count++] = toProxy_.front();
                toProxy_.pop_front();
            }
            return count;
        }
        *error = CloseReason::Normal;
        return 0;
    }

    bool write(const uint8_t* data, size_t length, CloseReason* error) override {
        std::unique_lock<std::mutex> lock(mu_);
        if (cancelled_ || proxyClosed_) {
            *error = CloseReason::Aborted;
            return false;
        }
        fromProxy_.insert(fromProxy_.end(), data, data + length);
        cv_.notify_all();
        if (blockWrites) {
            cv_.wait(lock, [&] { return cancelled_ || proxyClosed_; });
            *error = CloseReason::Aborted;
            return false;
        }
        return true;
    }

    void finishUpload() override {
        std::lock_guard<std::mutex> lock(mu_);
        finished_ = true;
        cv_.notify_all();
    }

    bool waitUploadEnd() {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, std::chrono::seconds(2), [&] { return finished_; });
    }

    void close() override {
        std::lock_guard<std::mutex> lock(mu_);
        proxyClosed_ = true;
        cv_.notify_all();
    }

    void cancel() override {
        std::lock_guard<std::mutex> lock(mu_);
        cancelled_ = true;
        cv_.notify_all();
    }

    void serverSend(const std::string& data) {
        std::lock_guard<std::mutex> lock(mu_);
        if (serverClosed_ || cancelled_) return;
        toProxy_.insert(toProxy_.end(), data.begin(), data.end());
        cv_.notify_all();
    }

    void serverFinish() {
        std::lock_guard<std::mutex> lock(mu_);
        serverClosed_ = true;
        cv_.notify_all();
    }

    bool serverReceive(std::string& output, size_t count, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lock(mu_);
        bool ready = cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
            return fromProxy_.size() >= count || proxyClosed_ || cancelled_;
        });
        if (!ready || fromProxy_.size() < count) return false;
        output.clear();
        for (size_t i = 0; i < count; ++i) {
            output.push_back(static_cast<char>(fromProxy_.front()));
            fromProxy_.pop_front();
        }
        return true;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<uint8_t> toProxy_;
    std::deque<uint8_t> fromProxy_;
    bool finished_ = false;
    bool serverClosed_ = false;
    bool proxyClosed_ = false;
    bool cancelled_ = false;
};

class TestConnector final : public ITunnelConnector {
public:
    std::shared_ptr<IByteStream> connect(const std::string& host, uint16_t port,
                                         CloseReason* error,
                                         const std::atomic<bool>* cancel) override {
        (void)cancel;
        std::lock_guard<std::mutex> lock(mu_);
        calls_.push_back({host, port});
        if (fail_) {
            *error = failReason_;
            return nullptr;
        }
        if (stream_) return stream_;
        *error = CloseReason::Invalid;
        return nullptr;
    }

    void setStream(std::shared_ptr<IByteStream> stream) {
        std::lock_guard<std::mutex> lock(mu_);
        stream_ = std::move(stream);
    }

    void attachActivity(const IByteStream* stream, std::shared_ptr<ConnectionActivity> activity) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (stream == stream_.get()) activity_ = std::move(activity);
    }

    std::shared_ptr<ConnectionActivity> activity() const {
        std::lock_guard<std::mutex> lock(mu_);
        return activity_;
    }

    void setFailure(CloseReason reason) {
        std::lock_guard<std::mutex> lock(mu_);
        fail_ = true;
        failReason_ = reason;
    }

    std::vector<std::pair<std::string, uint16_t>> calls() const {
        std::lock_guard<std::mutex> lock(mu_);
        return calls_;
    }

private:
    mutable std::mutex mu_;
    std::vector<std::pair<std::string, uint16_t>> calls_;
    bool fail_ = false;
    CloseReason failReason_ = CloseReason::Connect;
    std::shared_ptr<IByteStream> stream_;
    std::shared_ptr<ConnectionActivity> activity_;
};

bool sendAll(SOCKET sock, const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        int count = send(sock, data.data() + offset,
                         static_cast<int>(std::min<size_t>(data.size() - offset, 65536)), 0);
        if (count <= 0) return false;
        offset += static_cast<size_t>(count);
    }
    return true;
}

std::string receiveAll(SOCKET sock) {
    std::string output;
    char buffer[4096];
    for (;;) {
        int count = recv(sock, buffer, sizeof(buffer), 0);
        if (count > 0) {
            output.append(buffer, static_cast<size_t>(count));
        } else {
            break;
        }
    }
    return output;
}

SOCKET connectLocal(uint16_t port) {
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;
    DWORD timeout = 5000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (connect(sock, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    return sock;
}

uint16_t localPort(SOCKET sock) {
    sockaddr_in address{};
    int length = sizeof(address);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&address), &length) != 0) return 0;
    return ntohs(address.sin_port);
}

std::wstring moduleName(bool fullPath) {
    wchar_t path[32768]{};
    DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    std::wstring name(path, length);
    if (!fullPath) name = name.substr(name.find_last_of(L"\\/") + 1);
    return name;
}

std::string requestThroughProxy(const std::shared_ptr<TestConnector>& connector,
                                const std::string& rawRequest) {
    ProxyServer proxy(connector, 0);
    proxy.start();
    SOCKET sock = connectLocal(proxy.port());
    if (sock == INVALID_SOCKET) {
        proxy.stop();
        return {};
    }
    bool sent = sendAll(sock, rawRequest);
    std::string response = receiveAll(sock);
    closesocket(sock);
    proxy.stop();
    CHECK(sent);
    return response;
}

bool startsWith(const std::string& value, const std::string& prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

void testScanResult() {
    uint8_t row[] = {3, 3, 6, 206, 255, 'a', 'p', '1', 1};
    WifiNetwork network;
    CHECK(decodeNetwork(row, sizeof(row), network) && network.saved);
    CHECK(network.ssid == "ap1" && network.rssi == -50 && network.channel == 6);
    CHECK(!decodeNetwork(row, sizeof(row) - 1, network));
    CHECK(!decodeNetwork(row, sizeof(row) - 2, network));
    row[1] = 0;
    CHECK(decodeNetwork(row, sizeof(row), network) && !network.saved);
    row[8] = 2;
    CHECK(!decodeNetwork(row, sizeof(row), network));
}

void testFinalHandshake() {
    std::cout << "schema 4 handshake and Wi-Fi slot validation\n";
    auto reply = [](const device_settings_t& values, uint16_t maxPayload) {
        auto encoded = encodeSettings(values, false);
        encoded.pop_back();
        std::vector<uint8_t> payload(2);
        writeLE16(payload.data(), maxPayload);
        payload.insert(payload.end(), encoded.begin(), encoded.end());
        return payload;
    };
    auto rejected = [](const std::vector<uint8_t>& payload) {
        PicoSession session;
        PicoSessionTest::feed(session, MessageType::HelloReply, payload);
        return !PicoSessionTest::helloDone(session) && !PicoSessionTest::helloOk(session);
    };

    device_settings_t values = pw_defaults();
    PicoSession session;
    PicoSessionTest::feed(session, MessageType::HelloReply, reply(values, 512));
    CHECK(PicoSessionTest::helloDone(session) && PicoSessionTest::helloOk(session));
    CHECK(session.maxTcpData() == 511);
    CHECK(session.maxConnections() == values.max_connections);
    auto applied = session.settings();
    CHECK(std::memcmp(&applied.values, &values, sizeof(values)) == 0);

    CHECK(rejected({0x00, 0x04, 0x80}));
    std::vector<uint8_t> v2{0x00, 0x04, 2};
    v2.insert(v2.end(), reinterpret_cast<const uint8_t*>(&values),
              reinterpret_cast<const uint8_t*>(&values) + offsetof(device_settings_t, pid));
    CHECK(v2.size() == 30 && rejected(v2));
    std::vector<uint8_t> v3{0x00, 0x04, 3};
    v3.insert(v3.end(), reinterpret_cast<const uint8_t*>(&values),
              reinterpret_cast<const uint8_t*>(&values) + offsetof(device_settings_t, vid));
    CHECK(v3.size() == 32 && rejected(v3));
    auto wrongSchema = reply(values, 1024);
    wrongSchema[2] = 3;
    CHECK(rejected(wrongSchema));
    auto truncated = reply(values, 1024);
    truncated.pop_back();
    CHECK(rejected(truncated));
    auto extended = reply(values, 1024);
    extended.push_back(0);
    CHECK(rejected(extended));
    auto smallPayload = reply(values, 1024);
    writeLE16(smallPayload.data(), 15);
    CHECK(rejected(smallPayload));
    auto largePayload = reply(values, 1024);
    writeLE16(largePayload.data(), 1025);
    CHECK(rejected(largePayload));
    auto invalid = values;
    invalid.pid[0] = invalid.pid[1] = 0;
    CHECK(rejected(reply(invalid, 1024)));

    std::wstring error;
    CHECK(!session.connectWifi("Home", "12345678", false, error, -1));
    CHECK(error == L"Invalid Wi-Fi slot.");
    CHECK(!session.connectWifi("Home", "12345678", false, error, static_cast<int>(PW_PROFILE_COUNT)));
    CHECK(error == L"Invalid Wi-Fi slot.");
}

void testDeviceSettings() {
    std::cout << "Pico settings, network validation and settings frames\n";
    device_settings_t s = pw_defaults();
    CHECK(pw_settings_valid(&s));
    CHECK(s.max_connections == 128 && s.auto_connect && s.reconnect && s.rssi_ticks == 3);
    CHECK(pw_vid(&s) == 0xCAFE && pw_pid(&s) == 0x0001 && usbManufacturerText(s) == L"PicoWisp");
    CHECK(pw_manufacturer_length(&s) == 8 && pw_manufacturer_valid(&s));
    s.profile = 2;
    s.led = 2;
    s.join_seconds = 60;
    s.retry_seconds = 10;
    s.tcp_seconds = 5;
    s.region = 7;
    s.rssi_ticks = 20;
    s.wifi_power_save = 2;
    s.auto_connect = 0;
    s.reconnect = 0;
    CHECK(pw_pid(&s) == 0x0001);
    s.pid[0] = s.pid[1] = 0;
    CHECK(!pw_settings_valid(&s));
    s.pid[0] = s.pid[1] = 255;
    CHECK(!pw_settings_valid(&s));
    s.pid[0] = 0x34; s.pid[1] = 0x12;
    CHECK(pw_pid(&s) == 0x1234);
    s.vid[0] = s.vid[1] = 0;
    CHECK(!pw_settings_valid(&s));
    s.vid[0] = s.vid[1] = 255;
    CHECK(!pw_settings_valid(&s));
    s.vid[0] = 0x34; s.vid[1] = 0x12;
    CHECK(pw_vid(&s) == 0x1234 && pw_settings_valid(&s));
    CHECK(!setUsbManufacturer(s, L""));
    CHECK(!setUsbManufacturer(s, L"   "));
    CHECK(!setUsbManufacturer(s, L"Bad\tname"));
    CHECK(!setUsbManufacturer(s, std::wstring_view(L"A\0B", 3)));
    CHECK(!setUsbManufacturer(s, std::wstring(33, L'A')));
    CHECK(setUsbManufacturer(s, std::wstring(32, L'A')));
    CHECK(pw_manufacturer_length(&s) == 32 && pw_manufacturer_valid(&s) && usbManufacturerText(s) == std::wstring(32, L'A'));
    CHECK(setUsbManufacturer(s, L"Caf\u00E9 \u00B5Lab \U0001F600"));
    CHECK(pw_manufacturer_valid(&s) && usbManufacturerText(s) == L"Caf\u00E9 \u00B5Lab \U0001F600");
    CHECK(!setUsbManufacturer(s, std::wstring(1, static_cast<wchar_t>(0xD83D))));
    CHECK(!setUsbManufacturer(s, std::wstring{L'A', static_cast<wchar_t>(0xDE00)}));
    CHECK(setUsbManufacturer(s, L"PicoWisp"));
    s.manufacturer[18] = 1;
    CHECK(!pw_settings_valid(&s));
    s.manufacturer[18] = 0;
    CHECK(setUsbManufacturer(s, L"Acme \u00B5Lab"));
    auto backup = settingsBackup(s);
    PicoSettings restored;
    CHECK(readSettingsBackup(backup, restored));
    CHECK(!std::memcmp(&restored.values, &s, sizeof(s)));
    for (size_t i = 0; i < backup.size(); ++i) {
        auto damaged = backup;
        damaged[i] ^= 1;
        CHECK(!readSettingsBackup(damaged, restored));
    }
    backup.push_back(1);
    CHECK(!readSettingsBackup(backup, restored));
    backup.resize(backup.size() - 2);
    CHECK(!readSettingsBackup(backup, restored));
    auto v3Backup = backup;
    v3Backup.resize(5 + offsetof(device_settings_t, vid) + 2);
    v3Backup[4] = 3;
    writeLE16(v3Backup.data() + v3Backup.size() - 2, crc16(v3Backup.data(), v3Backup.size() - 2));
    CHECK(!readSettingsBackup(v3Backup, restored));
    auto invalidBackup = s;
    invalidBackup.profile = PW_PROFILE_COUNT;
    CHECK(!readSettingsBackup(settingsBackup(invalidBackup), restored));
    auto bytes = encodeSettings(s, true);
    CHECK(bytes.size() == 97 && bytes.front() == 4 && bytes.back() == 1);
    PicoSettings out;
    CHECK(decodeSettings(bytes.data(), bytes.size() - 1, out));
    CHECK(std::memcmp(&out.values, &s, sizeof(s)) == 0);
    CHECK(!decodeSettings(bytes.data(), bytes.size(), out));
    CHECK(!decodeSettings(bytes.data(), 0, out));
    bytes[0] = 1;
    CHECK(!decodeSettings(bytes.data(), bytes.size() - 1, out));
    for (size_t i = 1; i <= 11; ++i) {
        auto bad = encodeSettings(s, false);
        bad[i] = 255;
        CHECK(!decodeSettings(bad.data(), bad.size() - 1, out));
    }
    CHECK(InetPtonA(AF_INET, "192.168.1.10", s.ip) == 1);
    CHECK(!pw_settings_valid(&s));
    InetPtonA(AF_INET, "255.255.255.0", s.mask);
    InetPtonA(AF_INET, "192.168.1.1", s.gateway);
    CHECK(!pw_settings_valid(&s));
    InetPtonA(AF_INET, "192.168.1.1", s.dns);
    CHECK(pw_settings_valid(&s));
    s.gateway[2] = 2;
    CHECK(!pw_settings_valid(&s));
    s.gateway[2] = 1;
    s.ip[3] = 255;
    CHECK(!pw_settings_valid(&s));
    s.ip[3] = 10;
    s.mask[1] = 0;
    CHECK(!pw_settings_valid(&s));
    s = pw_defaults();
    s.join_seconds = 9;
    CHECK(!pw_settings_valid(&s));
    s.join_seconds = 10;
    s.tcp_seconds = 4;
    CHECK(!pw_settings_valid(&s));
    s.tcp_seconds = 60;
    s.retry_seconds = 0;
    CHECK(!pw_settings_valid(&s));
}

void testTcpBatches() {
    std::cout << "batched serial writes and fragmented reads\n";
    for (size_t size : {1, 1023, 1024, 4092, 4096, 5115}) {
        std::vector<uint8_t> data(size), received;
        for (size_t i = 0; i < size; ++i) data[i] = static_cast<uint8_t>(i);
        auto bytes = encodeTcpBatch(127, data.data(), size, kMaxTcpData);
        CHECK(bytes.size() == size + ((size + 1022) / 1023) * 9);
        FrameDecoder decoder;
        for (size_t offset = 0; offset < bytes.size(); offset += 64) {
            decoder.feed(bytes.data() + offset, std::min<size_t>(64, bytes.size() - offset),
                         [&](MessageType type, const std::vector<uint8_t>& payload) {
                CHECK(type == MessageType::TcpDataIn && payload.size() > 1 && payload[0] == 127);
                received.insert(received.end(), payload.begin() + 1, payload.end());
            });
        }
        CHECK(received == data);
    }
}

void testCrcAndFrameRoundTrip() {
    std::cout << "crc + frame codec\n";
    CHECK(lastSampleStamp(L"") == 0);
    CHECK(lastSampleStamp(L"123,456\r\n") == 123);
    CHECK(lastSampleStamp(L"pc_ms,pc_B\r\n123,456\r\n4294967300,789\r\n") == 4294967300ULL);
    std::vector<uint8_t> sample(PW_PERF_COUNT * sizeof(uint32_t));
    CHECK(perfRow(sample).empty());
    sample[PW_span_ms * 4] = 0xd0;
    sample[PW_span_ms * 4 + 1] = 7;
    CHECK(perfRow(sample).starts_with(L",0,2000,"));
    sample[PW_max_loop_us * 4] = 31;
    CHECK(perfRow(sample).ends_with(L",0,31"));
    auto wrongSize = sample;
    wrongSize.resize((PW_PERF_COUNT + 1) * 4);
    CHECK(perfRow(wrongSize).empty());
    wrongSize = sample;
    wrongSize.push_back(0);
    CHECK(perfRow(wrongSize).empty());
    sample.pop_back();
    CHECK(perfRow(sample).empty());
    pw_open_timing_t timing{};
    std::vector<uint8_t> record{1,2,0,0, 3,0,0,0, 4,0,1,0, 0,32, 127,2};
    CHECK(decodeOpenTiming(record, timing));
    CHECK(timing.id == 127 && timing.syn_retries == 2 && timing.ahead_bytes == 8192);
    CHECK(timing.handshake_us == 513 && timing.notify_us == 3 && timing.dequeue_us == 65540);
    record.pop_back();
    CHECK(!decodeOpenTiming(record, timing));
    record.resize(17);
    CHECK(!decodeOpenTiming(record, timing));
    CHECK(uploadBurst(1, 1023) == 5115);
    CHECK(uploadBurst(2, 1023) == 2046);
    CHECK(uploadBurst(128, 256) == 512);
    std::vector<uint8_t> health{0,128,1,0, 0,4,0,0, 0,8,0,0, 3,0,0,0, 1,0,0,0};
    auto heap = decodeHealth(health);
    CHECK(heap.capacity == 98304 && heap.used == 1024 && heap.peak == 2048);
    CHECK(heap.failures == 3 && heap.watchdog == 1);
    health[5] = 9;
    CHECK(!decodeHealth(health).capacity);
    health[5] = 4;
    health[10] = 2;
    CHECK(!decodeHealth(health).capacity);
    health[10] = 0;
    health[16] = 2;
    CHECK(!decodeHealth(health).capacity);
    health.pop_back();
    CHECK(!decodeHealth(health).capacity);
    auto names = decodeProfiles({1, 'a', 0, 2, 'b', 'c'});
    CHECK(names.size() == 3 && names[0] == "a" && names[1].empty() && names[2] == "bc");
    CHECK(decodeProfiles({0, 0, 0}).size() == 3);
    CHECK(decodeProfiles({0, 0, 0, 1}).empty());
    CHECK(decodeProfiles({0, 0, 2, 'a'}).empty());
    CHECK(decodeProfiles({0, 0}).empty());
    auto info = decodeDeviceInfo({1, 2, 3, 4, 14, 160, 45, '1', '.', '0', '.', '1'});
    CHECK(info.ringCount == 14 && !info.peaks.sampled);
    sample.resize(PW_PERF_COUNT * 4);
    sample[PW_rings_peak * 4] = 6;
    sample[PW_queue_peak_B * 4 + 1] = 32;
    CHECK(!perfRow(sample, &info.peaks).empty() && info.peaks.sampled);
    sample[PW_rings_peak * 4] = 2;
    sample[PW_queue_peak_B * 4 + 1] = 35;
    perfRow(sample, &info.peaks);
    CHECK(info.peaks.rings == 6 && info.peaks.queueBytes == 8960);
    sample.pop_back();
    sample[PW_rings_peak * 4] = 9;
    CHECK(perfRow(sample, &info.peaks).empty() && info.peaks.rings == 6);
    CHECK(info.version == "1.0.1" && info.uptime == 0x04030201u && info.ringBytes == 14 * 11680);
    CHECK(decodeDeviceInfo({1, 2, 3, 4, 14, 160, 45}).version.empty());
    CHECK(decodeDeviceInfo({1, 2, 3, 4, 14, 160, 45, 0}).version.empty());
    CHECK(static_cast<uint8_t>(MessageType::TcpTarget) == 0x91);
    auto target = decodeTcpTarget({7, 192, 168, 1, 20, 0xBB, 0x01});
    CHECK(target && target->id == 7 && target->ip == "192.168.1.20" && target->port == 443);
    CHECK(!decodeTcpTarget({}).has_value() && !decodeTcpTarget({0, 127, 0, 0, 1}).has_value());
    CHECK(encodeWifiConnect("Home", "12345678", false, -1).empty());
    CHECK(encodeWifiConnect("Home", "12345678", false, static_cast<int>(PW_PROFILE_COUNT)).empty());
    auto slotZeroWifi = encodeWifiConnect("Home", "12345678", false, 0);
    CHECK(slotZeroWifi.size() == 15 && slotZeroWifi[0] == 4 && slotZeroWifi[1] == 8 &&
          slotZeroWifi.back() == 0);
    auto slottedWifi = encodeWifiConnect("Home", "12345678", false, 2);
    CHECK(slottedWifi.size() == 15 && slottedWifi.back() == 2);
    auto savedWifi = encodeWifiConnect("Home", "", true, 1);
    CHECK(savedWifi.size() == 7 && savedWifi[1] == PW_USE_SAVED_KEY && savedWifi.back() == 1);
    auto boot = encodeFrame(MessageType::Bootsel, reinterpret_cast<const uint8_t*>("BOOTSEL"), 7);
    CHECK(boot.size() == kOverhead + 7 && boot[3] == 0x0A && !memcmp(boot.data() + 6, "BOOTSEL", 7));
    CHECK(static_cast<uint8_t>(MessageType::TcpConsumed) == 0x0B && kDownloadWindow == 32768);
    CHECK(static_cast<uint8_t>(MessageType::TcpFin) == 0x0C);
    CHECK(static_cast<uint8_t>(MessageType::Perf) == 0x8B);
    const uint8_t vector[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK(crc16(vector, sizeof(vector)) == 0x29B1);

    std::vector<uint8_t> hello = encodeFrame(MessageType::Hello);
    CHECK(hello.size() == kOverhead);
    CHECK(hello[0] == 0xA5 && hello[1] == 0x5A && hello[2] == 2 && hello[3] == 0x01);
    uint16_t helloCrc = crc16(hello.data() + 2, 4);
    CHECK(hello[6] == (helloCrc & 0xFF) && hello[7] == (helloCrc >> 8));

    const uint8_t payload[] = {0x01, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    std::vector<uint8_t> frame = encodeFrame(MessageType::TcpDataOut, payload, sizeof(payload));
    std::vector<uint8_t> stream = {0x00, 0xA5, 0x11};
    stream.insert(stream.end(), hello.begin(), hello.end());
    stream.insert(stream.end(), frame.begin(), frame.end());
    std::vector<std::pair<MessageType, std::vector<uint8_t>>> decoded;
    FrameDecoder decoder;
    for (uint8_t byte : stream) {
        decoder.feed(&byte, 1, [&](MessageType type, const std::vector<uint8_t>& data) {
            decoded.emplace_back(type, data);
        });
    }
    CHECK(decoded.size() == 2);
    CHECK(decoded.size() == 2 && decoded[0].first == MessageType::Hello && decoded[0].second.empty());
    CHECK(decoded.size() == 2 && decoded[1].first == MessageType::TcpDataOut &&
          decoded[1].second == std::vector<uint8_t>(payload, payload + sizeof(payload)));

    std::vector<uint8_t> bad = hello;
    bad.back() ^= 0xFF;
    bad.insert(bad.end(), hello.begin(), hello.end());
    decoded.clear();
    FrameDecoder resync;
    resync.feed(bad.data(), bad.size(), [&](MessageType type, const std::vector<uint8_t>& data) {
        decoded.emplace_back(type, data);
    });
    CHECK(decoded.size() == 1 && decoded[0].first == MessageType::Hello);
}

void testHttpForwarding() {
    std::cout << "http forwarding + header filtering\n";
    auto connector = std::make_shared<TestConnector>();
    auto remote = std::make_shared<MemoryStream>(
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello");
    connector->setStream(remote);
    std::string request =
        "GET http://example.com:8080/path?q=1 HTTP/1.1\r\n"
        "Host: example.com:8080\r\n"
        "Proxy-Connection: keep-alive\r\n"
        "proxy-authorization: Basic secret\r\n"
        "connection: keep-alive, X-Hop\r\n"
        "Keep-Alive: timeout=5\r\n"
        "Upgrade: h2c\r\n"
        "TE: trailers\r\n"
        "Trailer: X-Footer\r\n"
        "X-Test:  value \r\n"
        "Content-Length: 3\r\n"
        "\r\n"
        "abc";
    std::string response = requestThroughProxy(connector, request);
    CHECK(response == "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello");
    std::string expected =
        "GET /path?q=1 HTTP/1.1\r\n"
        "Host: example.com:8080\r\n"
        "X-Test:  value \r\n"
        "Content-Length: 3\r\n"
        "Connection: close\r\n"
        "\r\n"
        "abc";
    CHECK(remote->written() == expected);
    auto calls = connector->calls();
    CHECK(calls.size() == 1 && calls[0].first == "example.com" && calls[0].second == 8080);
}

void testHttpBinaryBodyAndDefaultPort() {
    std::cout << "http binary body + default port + query-only target\n";
    auto connector = std::make_shared<TestConnector>();
    auto remote = std::make_shared<MemoryStream>("HTTP/1.1 204 No Content\r\n\r\n");
    connector->setStream(remote);
    std::string body("a\0b\r\n", 5);
    std::string request = "POST http://example.com?x=1&y=2 HTTP/1.1\r\nHost: example.com\r\n"
                          "Content-Length: 5\r\n\r\n" + body;
    std::string response = requestThroughProxy(connector, request);
    CHECK(startsWith(response, "HTTP/1.1 204 No Content"));
    std::string expected = "POST /?x=1&y=2 HTTP/1.1\r\nHost: example.com\r\nContent-Length: 5\r\n"
                           "Connection: close\r\n\r\n" + body;
    CHECK(remote->written() == expected);
    auto calls = connector->calls();
    CHECK(calls.size() == 1 && calls[0].first == "example.com" && calls[0].second == 80);
}

void testHttpIdnHost() {
    std::cout << "http IDN target\n";
    auto connector = std::make_shared<TestConnector>();
    auto remote = std::make_shared<MemoryStream>("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    connector->setStream(remote);
    std::string request = "GET http://b\xC3\xBC" "cher.example/ HTTP/1.1\r\nHost: b\xC3\xBC" "cher.example\r\n\r\n";
    std::string response = requestThroughProxy(connector, request);
    CHECK(startsWith(response, "HTTP/1.1 200 OK"));
    auto calls = connector->calls();
    CHECK(calls.size() == 1 && calls[0].first == "xn--bcher-kva.example" && calls[0].second == 80);
}

void testHttpErrors() {
    std::cout << "connect failure mapping\n";
    {
        auto connector = std::make_shared<TestConnector>();
        connector->setFailure(CloseReason::NoWifi);
        std::string response = requestThroughProxy(
            connector, "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n");
        CHECK(startsWith(response, "HTTP/1.1 503 Service Unavailable\r\n"));
        CHECK(response.find("\r\n\r\nPicoWisp: Pico Wi-Fi is not connected.\r\n") != std::string::npos);
        CHECK(response.find("Content-Length: 40\r\n") != std::string::npos);
    }
    {
        auto connector = std::make_shared<TestConnector>();
        connector->setFailure(CloseReason::Timeout);
        std::string response = requestThroughProxy(
            connector, "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n");
        CHECK(startsWith(response, "HTTP/1.1 504 Gateway Timeout\r\n"));
        CHECK(response.find("Connection to the target timed out.") != std::string::npos);
    }
    {
        auto connector = std::make_shared<TestConnector>();
        connector->setFailure(CloseReason::Connect);
        std::string response = requestThroughProxy(
            connector, "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n");
        CHECK(startsWith(response, "HTTP/1.1 502 Bad Gateway\r\n"));
        CHECK(response.find("Connection to the target failed.") != std::string::npos);
    }
    {
        auto connector = std::make_shared<TestConnector>();
        connector->setFailure(CloseReason::NoWifi);
        std::string response = requestThroughProxy(
            connector, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
        CHECK(startsWith(response, "HTTP/1.1 503 Service Unavailable\r\n"));
    }
}

void testHttpBadRequests() {
    std::cout << "malformed / unsupported requests\n";
    auto connector = std::make_shared<TestConnector>();
    auto remote = std::make_shared<MemoryStream>("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    connector->setStream(remote);
    struct Case {
        std::string request;
        const char* status;
        const char* detail;
    };
    std::vector<Case> cases = {
        {"GET /relative HTTP/1.1\r\nHost: example.com\r\n\r\n", "HTTP/1.1 400 Bad Request\r\n",
         "Only absolute http:// URLs and CONNECT are supported."},
        {"GET https://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n",
         "HTTP/1.1 400 Bad Request\r\n", "Only absolute http:// URLs and CONNECT are supported."},
        {"GET http://example.com/#frag HTTP/1.1\r\nHost: example.com\r\n\r\n",
         "HTTP/1.1 400 Bad Request\r\n", "Invalid request target."},
        {"GET http://[::1]/ HTTP/1.1\r\nHost: [::1]\r\n\r\n", "HTTP/1.1 502 Bad Gateway\r\n",
         "IPv6 targets are not supported."},
        {"CONNECT [::1]:443 HTTP/1.1\r\nHost: [::1]:443\r\n\r\n",
         "HTTP/1.1 502 Bad Gateway\r\n", "IPv6 targets are not supported."},
        {"CONNECT example.com HTTP/1.1\r\nHost: example.com\r\n\r\n",
         "HTTP/1.1 400 Bad Request\r\n", "CONNECT requires host:port."},
        {"CONNECT example.com:0 HTTP/1.1\r\nHost: example.com:0\r\n\r\n",
         "HTTP/1.1 400 Bad Request\r\n", "Invalid CONNECT port."},
        {"GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n folded: x\r\n\r\n",
         "HTTP/1.1 400 Bad Request\r\n", "Folded headers are not supported."},
        {"GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\nBadHeader\r\n\r\n",
         "HTTP/1.1 400 Bad Request\r\n", "Malformed request header."},
        {"BROKEN\r\n\r\n", "HTTP/1.1 400 Bad Request\r\n", "Malformed request line."},
    };
    for (const Case& item : cases) {
        std::string response = requestThroughProxy(connector, item.request);
        CHECK(startsWith(response, item.status));
        CHECK(response.find(std::string("\r\n\r\nPicoWisp: ") + item.detail + "\r\n") !=
              std::string::npos);
    }
    CHECK(connector->calls().empty());

    std::string huge = "GET http://example.com/ HTTP/1.1\r\nX-Large: ";
    huge.append(66000, 'a');
    huge += "\r\n\r\n";
    std::string response = requestThroughProxy(connector, huge);
    CHECK(startsWith(response, "HTTP/1.1 431 Request Header Fields Too Large\r\n"));
    CHECK(response.find("Request headers are too large.") != std::string::npos);
    CHECK(connector->calls().empty());
}

void testConnectTunnel() {
    std::cout << "CONNECT tunnel relay\n";
    auto connector = std::make_shared<TestConnector>();
    auto pipe = std::make_shared<PipeStream>();
    connector->setStream(pipe);
    ProxyServer proxy(connector, 0);
    std::atomic<unsigned> capacity{0};
    proxy.onUploadQueue = [&](unsigned bytes, unsigned) { capacity = bytes; };
    proxy.start();
    SOCKET sock = connectLocal(proxy.port());
    CHECK(sock != INVALID_SOCKET);
    if (sock == INVALID_SOCKET) {
        proxy.stop();
        return;
    }
    std::string request =
        "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\nEARLY";
    CHECK(sendAll(sock, request));
    std::string responseHead;
    char buffer[256];
    while (responseHead.find("\r\n\r\n") == std::string::npos) {
        int count = recv(sock, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        responseHead.append(buffer, static_cast<size_t>(count));
    }
    CHECK(responseHead == "HTTP/1.1 200 Connection Established\r\nProxy-Agent: PicoWisp\r\n\r\n");
    std::string received;
    CHECK(pipe->serverReceive(received, 5));
    CHECK(received == "EARLY");

    CHECK(sendAll(sock, "ping"));
    CHECK(pipe->serverReceive(received, 4));
    CHECK(received == "ping");
    std::string bulk(128 * 1024, 'X');
    for (size_t i = 0; i < bulk.size(); ++i) bulk[i] = static_cast<char>(i % 251);
    CHECK(sendAll(sock, bulk));
    CHECK(pipe->serverReceive(received, bulk.size()));
    CHECK(received == bulk);
    CHECK(capacity.load() == 8192);
    CHECK(shutdown(sock, SD_SEND) == 0);
    CHECK(pipe->waitUploadEnd());
    pipe->serverSend("pong");
    std::string got;
    while (got.size() < 4) {
        int count = recv(sock, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        got.append(buffer, static_cast<size_t>(count));
    }
    CHECK(got == "pong");
    pipe->serverFinish();
    CHECK(recv(sock, buffer, sizeof(buffer), 0) == 0);
    closesocket(sock);
    proxy.stop();
    auto calls = connector->calls();
    CHECK(calls.size() == 1 && calls[0].first == "example.com" && calls[0].second == 443);
    CHECK(!proxy.isRunning());
}

void testProtocolDetection() {
    std::cout << "tunnel protocol header detection\n";
    auto text = [](const char* value) { return std::vector<uint8_t>(value, value + std::strlen(value)); };
    struct Case {
        const char* name;
        uint16_t port;
        bool fromServer;
        std::vector<uint8_t> bytes;
        TunnelProtocol expected;
        bool unknownBefore;
    };
    const std::vector<Case> cases = {
        {"TLS on 443", 443, false, {0x16, 0x03, 0x01, 0x00, 0x05}, TunnelProtocol::Https, true},
        {"TLS on 8443", 8443, true, {0x17, 0x03, 0x03, 0x00, 0x01}, TunnelProtocol::Https, false},
        {"implicit TLS elsewhere", 993, true, {0x16, 0x03, 0x03, 0x00, 0x04}, TunnelProtocol::Tls, false},
        {"HTTP request", 8080, false, text("GET / HTTP/1.1\r\n"), TunnelProtocol::Http, false},
        {"HTTP response", 8080, true, text("HTTP/1.1 200 OK\r\n"), TunnelProtocol::Http, false},
        {"SSH banner", 2222, true, text("SSH-2.0-OpenSSH_9.6\r\n"), TunnelProtocol::Ssh, false},
        {"DNS over TCP", 53, false, {0x00, 0x1d, 0x12, 0x34, 0x01, 0x00}, TunnelProtocol::Dns, false},
        {"SMTP greeting", 587, true, text("220 mail.example ESMTP\r\n"), TunnelProtocol::Smtp, false},
        {"SMTP client", 25, false, text("EHLO client.example\r\n"), TunnelProtocol::Smtp, false},
        {"FTP greeting", 21, true, text("220-FileZilla Server\r\n"), TunnelProtocol::Ftp, false},
        {"POP3 greeting", 110, true, text("+OK ready\r\n"), TunnelProtocol::Pop3, false},
        {"IMAP greeting", 143, true, text("* OK [CAPABILITY IMAP4rev1] ready\r\n"), TunnelProtocol::Imap, false},
        {"MQTT CONNECT", 1883, false, {0x10, 0x0c, 0x00, 0x04, 'M', 'Q', 'T', 'T'}, TunnelProtocol::Mqtt, false},
    };
    for (const Case& item : cases) {
        ConnectionActivity activity;
        activity.protocol.store(item.unknownBefore ? TunnelProtocol::Unknown : TunnelProtocol::Tcp);
        ProtocolSniffer sniffer(item.port, item.fromServer);
        for (uint8_t byte : item.bytes) sniffer.feed(&byte, 1, activity);
        check(activity.protocol.load() == item.expected, item.name, __LINE__);
    }
    ConnectionActivity http;
    http.protocol.store(TunnelProtocol::Http);
    ProtocolSniffer plain(22, true);
    auto banner = text("SSH-2.0-OpenSSH_9.6\r\n");
    plain.feed(banner.data(), banner.size(), http);
    CHECK(http.protocol.load() == TunnelProtocol::Http);
    ConnectionActivity unrelated;
    unrelated.protocol.store(TunnelProtocol::Tcp);
    ProtocolSniffer unknown(443, false);
    std::vector<uint8_t> random(64, 0x41);
    unknown.feed(random.data(), random.size(), unrelated);
    CHECK(unrelated.protocol.load() == TunnelProtocol::Tcp);
    ConnectionActivity wrongPort;
    wrongPort.protocol.store(TunnelProtocol::Tcp);
    ProtocolSniffer smtpOnOtherPort(8080, true);
    auto greeting = text("220 mail.example ESMTP\r\n");
    smtpOnOtherPort.feed(greeting.data(), greeting.size(), wrongPort);
    CHECK(wrongPort.protocol.load() == TunnelProtocol::Tcp);
}

void testDetectedTunnelProtocols() {
    std::cout << "proxy publishes protocols detected in tunnel traffic\n";
    auto reaches = [](const std::atomic<TunnelProtocol>& value, TunnelProtocol expected) {
        for (int attempt = 0; attempt < 1000 && value.load() != expected; ++attempt) Sleep(1);
        return value.load() == expected;
    };
    auto runTunnel = [&](const std::string& authority, const std::string& serverBytes,
                         const std::string& clientBytes, TunnelProtocol expected) {
        auto connector = std::make_shared<TestConnector>();
        auto pipe = std::make_shared<PipeStream>();
        connector->setStream(pipe);
        ProxyServer proxy(connector, 0);
        proxy.start();
        SOCKET client = connectLocal(proxy.port());
        CHECK(client != INVALID_SOCKET);
        if (client == INVALID_SOCKET) return proxy.stop();
        CHECK(sendAll(client, "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n\r\n"));
        std::string head;
        char buffer[512];
        while (head.find("\r\n\r\n") == std::string::npos) {
            int count = recv(client, buffer, sizeof(buffer), 0);
            if (count <= 0) break;
            head.append(buffer, static_cast<size_t>(count));
        }
        CHECK(startsWith(head, "HTTP/1.1 200 Connection Established\r\n"));
        auto activity = connector->activity();
        CHECK(activity != nullptr);
        if (activity) {
            CHECK(activity->protocol.load() == TunnelProtocol::Tcp);
            if (!serverBytes.empty()) {
                pipe->serverSend(serverBytes);
                std::string received;
                size_t offset = 0;
                while (offset < serverBytes.size()) {
                    int count = recv(client, buffer, sizeof(buffer), 0);
                    if (count <= 0) break;
                    offset += static_cast<size_t>(count);
                }
                CHECK(offset == serverBytes.size());
                CHECK(reaches(activity->protocol, expected));
            }
            if (!clientBytes.empty()) {
                CHECK(sendAll(client, clientBytes));
                std::string received;
                CHECK(pipe->serverReceive(received, clientBytes.size()));
                CHECK(reaches(activity->protocol, expected));
            }
        }
        closesocket(client);
        pipe->serverFinish();
        proxy.stop();
    };
    const char tlsReply[] = "\x16\x03\x03\x00\x04\x02\x00\x00\x00";
    runTunnel("secure.example:443", std::string(tlsReply, sizeof(tlsReply) - 1), {}, TunnelProtocol::Https);
    runTunnel("shell.example:22", {}, "SSH-2.0-OpenSSH_9.6\r\n", TunnelProtocol::Ssh);
}

void testConnectionActivity() {
    std::cout << "connection protocol, client endpoint, process, start time and counters\n";
    auto connector = std::make_shared<TestConnector>();
    auto remote = std::make_shared<MemoryStream>("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    connector->setStream(remote);
    ProxyServer proxy(connector, 0);
    proxy.start();
    auto before = std::chrono::system_clock::now();
    SOCKET sock = connectLocal(proxy.port());
    CHECK(sock != INVALID_SOCKET);
    if (sock == INVALID_SOCKET) {
        proxy.stop();
        return;
    }
    uint16_t port = localPort(sock);
    CHECK(sendAll(sock, "POST http://example.com/upload HTTP/1.1\r\nHost: example.com\r\n"
                        "Content-Length: 4\r\n\r\ndata"));
    std::string response = receiveAll(sock);
    auto after = std::chrono::system_clock::now();
    closesocket(sock);
    proxy.stop();
    auto activity = connector->activity();
    CHECK(activity != nullptr);
    if (!activity) return;
    CHECK(activity->protocol.load() == TunnelProtocol::Http);
    CHECK(activity->localAddress == L"127.0.0.1:" + std::to_wstring(port));
    CHECK(activity->startedAt >= before && activity->startedAt <= after);
    CHECK(activity->processName == moduleName(false));
    CHECK(activity->processPath == moduleName(true));
    CHECK(activity->bytesUp.load() == remote->written().size());
    CHECK(activity->bytesDown.load() == response.size());
    CHECK(response == "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");

    auto browserConnector = std::make_shared<TestConnector>();
    auto browserRemote = std::make_shared<MemoryStream>("HTTP/1.1 204 No Content\r\n\r\n");
    browserConnector->setStream(browserRemote);
    ProxyServer browserProxy(browserConnector, 0);
    browserProxy.attributeToSelf = true;
    browserProxy.start();
    SOCKET browserSock = connectLocal(browserProxy.port());
    CHECK(browserSock != INVALID_SOCKET);
    if (browserSock == INVALID_SOCKET) {
        browserProxy.stop();
        return;
    }
    uint16_t browserPort = localPort(browserSock);
    CHECK(sendAll(browserSock, "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n"));
    std::string browserResponse = receiveAll(browserSock);
    closesocket(browserSock);
    browserProxy.stop();
    auto browserActivity = browserConnector->activity();
    CHECK(browserActivity != nullptr);
    if (!browserActivity) return;
    CHECK(browserActivity->protocol.load() == TunnelProtocol::Http);
    CHECK(browserActivity->processName == moduleName(false));
    CHECK(browserActivity->processPath == moduleName(true));
    CHECK(browserActivity->localAddress == L"127.0.0.1:" + std::to_wstring(browserPort));
    CHECK(browserResponse == "HTTP/1.1 204 No Content\r\n\r\n");

    auto tunnelConnector = std::make_shared<TestConnector>();
    auto pipe = std::make_shared<PipeStream>();
    tunnelConnector->setStream(pipe);
    ProxyServer tunnelProxy(tunnelConnector, 0);
    tunnelProxy.start();
    SOCKET tunnel = connectLocal(tunnelProxy.port());
    CHECK(tunnel != INVALID_SOCKET);
    if (tunnel == INVALID_SOCKET) {
        tunnelProxy.stop();
        return;
    }
    port = localPort(tunnel);
    CHECK(sendAll(tunnel, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\nEARLY"));
    std::string head;
    char buffer[256];
    while (head.find("\r\n\r\n") == std::string::npos) {
        int count = recv(tunnel, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        head.append(buffer, static_cast<size_t>(count));
    }
    CHECK(startsWith(head, "HTTP/1.1 200 Connection Established\r\n"));
    auto tunnelActivity = tunnelConnector->activity();
    CHECK(tunnelActivity != nullptr);
    if (tunnelActivity) {
        CHECK(tunnelActivity->protocol.load() == TunnelProtocol::Tcp);
        CHECK(tunnelActivity->localAddress == L"127.0.0.1:" + std::to_wstring(port));
        std::string received;
        CHECK(pipe->serverReceive(received, 5));
        CHECK(sendAll(tunnel, "ping"));
        CHECK(pipe->serverReceive(received, 4));
        auto reaches = [](const std::atomic<uint64_t>& value, uint64_t expected) {
            for (int attempt = 0; attempt < 500 && value.load() != expected; ++attempt) Sleep(1);
            return value.load() == expected;
        };
        CHECK(reaches(tunnelActivity->bytesUp, 9));
        CHECK(tunnelActivity->bytesDown.load() == 0);
        pipe->serverSend("pong!");
        std::string got;
        while (got.size() < 5) {
            int count = recv(tunnel, buffer, sizeof(buffer), 0);
            if (count <= 0) break;
            got.append(buffer, static_cast<size_t>(count));
        }
        CHECK(got == "pong!");
        CHECK(reaches(tunnelActivity->bytesDown, 5));
    }
    closesocket(tunnel);
    pipe->serverFinish();
    tunnelProxy.stop();
}

void testBlockedInitialRequest() {
    auto connector = std::make_shared<TestConnector>();
    auto pipe = std::make_shared<PipeStream>();
    pipe->blockWrites = true;
    connector->setStream(pipe);
    ProxyServer proxy(connector, 0);
    proxy.idleSeconds = 1;
    proxy.start();
    SOCKET sock = connectLocal(proxy.port());
    CHECK(sendAll(sock, "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n"));
    std::string sent;
    CHECK(pipe->serverReceive(sent, 1));
    CHECK(pipe->waitClosed(3000));
    closesocket(sock);
    proxy.stop();
}

void testStopCancelsTunnel(bool blocked = false, bool halfClose = false) {
    std::cout << (halfClose ? "half-close during blocked upload\n" :
                  blocked ? "reset during blocked upload\n" : "stop cancels active tunnel\n");
    auto connector = std::make_shared<TestConnector>();
    auto pipe = std::make_shared<PipeStream>();
    pipe->blockWrites = blocked;
    connector->setStream(pipe);
    ProxyServer proxy(connector, 0);
    proxy.start();
    SOCKET sock = connectLocal(proxy.port());
    CHECK(sock != INVALID_SOCKET);
    if (sock == INVALID_SOCKET) {
        proxy.stop();
        return;
    }
    CHECK(sendAll(sock, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n"));
    std::string head;
    char buffer[256];
    while (head.find("\r\n\r\n") == std::string::npos) {
        int count = recv(sock, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        head.append(buffer, static_cast<size_t>(count));
    }
    CHECK(startsWith(head, "HTTP/1.1 200 Connection Established\r\n"));
    if (blocked) {
        CHECK(sendAll(sock, "x"));
        std::string sent;
        CHECK(pipe->serverReceive(sent, 1));
        if (halfClose) {
            CHECK(shutdown(sock, SD_SEND) == 0);
            CHECK(!pipe->waitClosed(600));
            proxy.stop();
            closesocket(sock);
            return;
        }
        linger abortive{1, 0};
        CHECK(setsockopt(sock, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&abortive), sizeof(abortive)) == 0);
        closesocket(sock);
        CHECK(pipe->waitClosed(1500));
        proxy.stop();
        return;
    }
    auto start = std::chrono::steady_clock::now();
    proxy.stop();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    CHECK(!proxy.isRunning());
    CHECK(elapsed.count() < 2000);
    CHECK(recv(sock, buffer, sizeof(buffer), 0) <= 0);
    closesocket(sock);
}

void testStopCancelsIdleClient() {
    std::cout << "stop cancels idle client\n";
    auto connector = std::make_shared<TestConnector>();
    ProxyServer proxy(connector, 0);
    proxy.start();
    SOCKET sock = connectLocal(proxy.port());
    CHECK(sock != INVALID_SOCKET);
    if (sock == INVALID_SOCKET) {
        proxy.stop();
        return;
    }
    auto start = std::chrono::steady_clock::now();
    proxy.stop();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    CHECK(!proxy.isRunning());
    CHECK(elapsed.count() < 2000);
    char buffer[64];
    CHECK(recv(sock, buffer, sizeof(buffer), 0) <= 0);
    closesocket(sock);
}

void testProxyStartStopAndPortConflict() {
    std::cout << "start / stop / port conflict\n";
    auto connector = std::make_shared<TestConnector>();
    ProxyServer first(connector, 0);
    first.start();
    uint16_t port = first.port();
    CHECK(port != 0 && first.isRunning());
    ProxyServer second(connector, port);
    bool threw = false;
    try {
        second.start();
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(!second.isRunning());
    first.stop();
    CHECK(!first.isRunning());
    first.start();
    CHECK(first.isRunning());
    first.stop();
}


void testPreferences() {
    std::cout << "preferences: ranges, Unicode INI and traffic sampling\n";
    wchar_t temp[MAX_PATH]{}, path[MAX_PATH]{};
    DWORD size = GetTempPathW(MAX_PATH, temp);
    if (!size || size >= MAX_PATH || !GetTempFileNameW(temp, L"pw", 0, path)) { CHECK(false); return; }
    prefs::file = path;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD count = 0;
    CHECK(WriteFile(h, L"\xFEFF", 2, &count, nullptr));
    CloseHandle(h);
    CHECK(prefs::write(L"Homepage", L"https://example.org/caf\u00E9"));
    CHECK(prefs::read(L"Homepage") == L"https://example.org/caf\u00E9");
    CHECK(prefs::write(L"Port", L"65535", L"Proxy"));
    CHECK(prefs::number(L"Port", 7890, 1, 65535, L"Proxy") == 65535);
    for (auto bad : {L"-1", L"65536", L"0", L"22x"}) {
        prefs::write(L"Port", bad, L"Proxy");
        CHECK(prefs::number(L"Port", 7890, 1, 65535, L"Proxy") == 7890);
    }
    CHECK(DeleteFileW(path));
    CHECK(prefs::validUrl(L"http://10.0.0.1:3300/"));
    CHECK(prefs::validUrl(L"about:blank"));
    CHECK(!prefs::validUrl(L"file:///C:/"));
    CHECK(!prefs::validUrl(L"https://user:pass@example.org"));
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) {
        prefs::value[prefs::Interval] = i;
        prefs::value[prefs::Duration] = j;
        CHECK(prefs::samples() * prefs::interval() == (30000 << j));
    }
}

void testAddressHistory() {
    std::cout << "browser address completion, persistence and private sessions\n";
    wchar_t temp[MAX_PATH]{}, path[MAX_PATH]{};
    DWORD size = GetTempPathW(MAX_PATH, temp);
    if (!size || size >= MAX_PATH || !GetTempFileNameW(temp, L"pwh", 0, path)) { CHECK(false); return; }
    AddressHistory history;
    history.open(path);
    history.remember(L"https://www.baidu.com/");
    auto baidu = history.complete(L"bai");
    CHECK(baidu.url == L"https://www.baidu.com/" && baidu.suffix == L"du.com/");
    CHECK(history.complete(L"www.bai").suffix == L"du.com/");
    CHECK(history.complete(L"https://BAI").suffix == L"du.com/");
    CHECK(history.complete(L"http://bai").url.empty());
    history.remember(L"https://www.example.org/News");
    CHECK(history.complete(L"example.org/N").suffix == L"ews");
    CHECK(history.complete(L"example.org/n").url.empty());
    history.remember(L"https://example.test/First");
    history.remember(L"http://example.test/Second?query=secret#fragment");
    history.remember(L"https://user:password@private.test/");
    history.remember(L"about:blank");
    history.remember(L"file:///local");
    CHECK(history.complete(L"EXAM").url == L"http://example.test/Second");
    CHECK(history.complete(L"https://exa").url == L"https://example.test/First");
    CHECK(history.complete(L"example.test/first").url.empty());
    CHECK(history.complete(L"private").url.empty() && history.complete(L"about").url.empty());
    CHECK(history.complete(L"file").url.empty() && history.complete(L"").url.empty());
    history.remember(L"https://example.test/First");
    history.open(L"");
    history.remember(L"https://unrecorded.test/");
    CHECK(history.complete(L"exam").url.empty() && history.clear());
    AddressHistory reopened;
    reopened.open(path);
    CHECK(reopened.complete(L"exam").url == L"https://example.test/First");
    CHECK(reopened.complete(L"http://exa").url == L"http://example.test/Second");
    CHECK(reopened.complete(L"unrecorded").url.empty());
    CHECK(reopened.complete(L"baidu").suffix == L".com/");
    CHECK(reopened.clear() && reopened.complete(L"exam").url.empty());
    CHECK(GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES);
}

void testBrowserListener() {
    std::cout << "independent browser and application listeners\n";
    auto connector = std::make_shared<TestConnector>();
    connector->setFailure(CloseReason::NoWifi);
    ProxyServer browser(connector, 0), external(connector, 0);
    browser.start();
    CHECK(browser.port() && browser.bindAddress() == "127.0.0.1");
    auto browse = [&] {
        SOCKET sock = connectLocal(browser.port());
        CHECK(sock != INVALID_SOCKET);
        CHECK(sendAll(sock, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n"));
        CHECK(startsWith(receiveAll(sock), "HTTP/1.1 503"));
        closesocket(sock);
    };
    browse();
    external.start();
    CHECK(browser.port() != external.port());
    browse();
    external.stop();
    browse();
    CHECK(connector->calls().size() == 3);
    browser.stop();
}

void testProxyLimits() {
    std::cout << "proxy client cap and idle timeout\n";
    auto connector = std::make_shared<TestConnector>();
    connector->setStream(std::make_shared<PipeStream>());
    ProxyServer proxy(connector, 0);
    proxy.clientLimit = 1;
    proxy.idleSeconds = 1;
    proxy.start();
    SOCKET a = connectLocal(proxy.port());
    CHECK(sendAll(a, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n"));
    char data[256];
    CHECK(recv(a, data, sizeof(data), 0) > 0);
    SOCKET b = connectLocal(proxy.port());
    CHECK(b != INVALID_SOCKET);
    CHECK(recv(b, data, sizeof(data), 0) <= 0 && WSAGetLastError() != WSAETIMEDOUT);
    CHECK(recv(a, data, sizeof(data), 0) <= 0 && WSAGetLastError() != WSAETIMEDOUT);
    closesocket(b);
    closesocket(a);
    proxy.stop();
}

void testProxyBindAddress() {
    std::cout << "bind address configuration\n";
    auto connector = std::make_shared<TestConnector>();
    ProxyServer wildcard(connector, 0, {}, "0.0.0.0");
    wildcard.start();
    CHECK(wildcard.isRunning());
    CHECK(wildcard.bindAddress() == "0.0.0.0");
    SOCKET sock = connectLocal(wildcard.port());
    CHECK(sock != INVALID_SOCKET);
    if (sock != INVALID_SOCKET) closesocket(sock);
    wildcard.stop();

    ProxyServer invalid(connector, 0, {}, "not-an-address");
    bool threw = false;
    try {
        invalid.start();
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(!invalid.isRunning());
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cout << "WSAStartup failed\n";
        return 1;
    }
    testCrcAndFrameRoundTrip();
    testScanResult();
    testFinalHandshake();
    testDeviceSettings();
    testTcpBatches();
    testHttpForwarding();
    testHttpBinaryBodyAndDefaultPort();
    testHttpIdnHost();
    testHttpErrors();
    testHttpBadRequests();
    testConnectTunnel();
    testProtocolDetection();
    testConnectionActivity();
    testDetectedTunnelProtocols();
    testBlockedInitialRequest();
    testStopCancelsTunnel();
    testStopCancelsTunnel(true);
    testStopCancelsTunnel(true, true);
    testStopCancelsIdleClient();
    testProxyStartStopAndPortConflict();
    testPreferences();
    testAddressHistory();
    testBrowserListener();
    testProxyLimits();
    testProxyBindAddress();
    WSACleanup();
    std::cout << (g_failed == 0 ? "All tests passed" : "Tests failed") << " (" << (g_checks - g_failed)
              << "/" << g_checks << " checks)\n";
    return g_failed == 0 ? 0 : 1;
}
