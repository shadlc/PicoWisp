#pragma once

#include "streams.h"

#include <bitset>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pw {

struct SerialPortInfo {
    std::wstring port;
    std::wstring name;
    bool isPicoWisp = false;  // Product name first; default USB ID only for unnamed ports.
};

struct ActiveConnection {
    uint8_t id = 0;
    uint64_t serial = 0;
    std::string host;
    std::string ip;
    uint16_t port = 0;
    TunnelProtocol protocol = TunnelProtocol::Unknown;
    std::wstring localAddress;
    std::wstring processName;
    std::wstring processPath;
    std::chrono::system_clock::time_point startedAt{};
    uint64_t bytesUp = 0;
    uint64_t bytesDown = 0;
};

struct ClosedConnection {
    ActiveConnection connection;
    std::chrono::system_clock::time_point closedAt{};
};

std::vector<SerialPortInfo> listSerialPorts();
std::wstring serialOpenError(const std::wstring& portName, DWORD code);

class PicoSession;

class PicoStream final : public IByteStream {
public:
    PicoStream(std::weak_ptr<PicoSession> owner, int id);

    int read(uint8_t* buffer, int length, CloseReason* error) override;
    bool write(const uint8_t* data, size_t length, CloseReason* error) override;
    void finishUpload() override;
    void close() override;
    void cancel() override;

private:
    friend class PicoSession;

    bool waitOpened(CloseReason* error);
    void onOpened(int credit);
    void addCredit(int amount);
    void onData(std::vector<uint8_t>&& data);
    void onRemoteClosed(CloseReason reason);
    void onLinkLost();

    std::weak_ptr<PicoSession> owner_;
    int id_;
    std::optional<pw_open_timing_t> openTiming_;
    // Published with the stream; only the serial reader updates these timestamps.
    std::chrono::steady_clock::time_point created_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point openedAt_{};
    std::mutex mu_;
    std::mutex writeMu_;
    std::condition_variable cv_;
    std::deque<std::vector<uint8_t>> incoming_;
    std::vector<uint8_t> current_;
    size_t currentOffset_ = 0;
    uint16_t consumed_ = 0;
    int credit_ = 0;
    bool opened_ = false;
    bool openFailed_ = false;
    CloseReason openFailReason_ = CloseReason::Aborted;
    bool remoteClosed_ = false;
    bool localClosed_ = false;
    bool linkLost_ = false;
    bool cancelled_ = false;
    CloseReason closeReason_ = CloseReason::Normal;
};

class PicoSession final : public ITunnelConnector,
                          public std::enable_shared_from_this<PicoSession> {
public:
    std::atomic<int> connectTimeout{0};
    PicoSession();
    ~PicoSession() override;

    PicoSession(const PicoSession&) = delete;
    PicoSession& operator=(const PicoSession&) = delete;

    std::function<void(const PicoStatus&)> onStatus;
    std::function<void(const std::wstring&)> onLost;

    bool open(const std::wstring& portName, int& maxConnections, std::wstring& error);
    void close();

    bool isOpen() const { return open_.load(); }
    void recordUploadQueue(unsigned capacity, unsigned pending);
    std::wstring performanceReport(uint64_t after = 0, bool header = true) const;
    std::optional<PicoStatus> status() const;
    DeviceInfo deviceInfo() const;
    int maxConnections() const;
    int maxTcpData() const { return maxTcpData_.load(); }
    PicoSettings settings() const;

    bool connectWifi(const std::string& ssid, const std::string& password, bool requireSaved, std::wstring& error,
                     int slot);
    bool disconnectWifi(std::wstring& error);
    bool scanNetworks(std::vector<WifiNetwork>& networks, std::wstring& error);
    bool requestBootsel();
    bool requestStatus();
    bool setDeviceSettings(const device_settings_t& values, bool forget, std::wstring& error);

    std::shared_ptr<IByteStream> connect(const std::string& host, uint16_t port,
                                          CloseReason* error,
                                          const std::atomic<bool>* cancel) override;
    void attachActivity(const IByteStream* stream, std::shared_ptr<ConnectionActivity> activity) override;
    void closeConnections(const std::vector<uint64_t>& serials);
    std::vector<ActiveConnection> activeConnections() const;
    std::vector<ClosedConnection> closedConnections() const;

private:
    friend class PicoStream;
    friend struct PicoSessionTest;

    struct TunnelInfo;
    void ioLoop();
    void processFrame(MessageType type, const std::vector<uint8_t>& payload);
    void handleLost(const std::wstring& error);
    ActiveConnection snapshotConnection(size_t id, const TunnelInfo& tunnel) const;
    void rememberClosed(size_t id);
    bool writeFrames(const std::vector<uint8_t>& frame, const PicoStream* stream = nullptr, bool upload = false);
    std::atomic<unsigned> uploading_{0};
    struct UploadSample {
        struct Timing {
            uint64_t count = 0, sum = 0, peak = 0;
            void add(uint64_t us) {
                ++count;
                sum += us;
                peak = std::max(peak, us);
            }
            std::wstring csv() const {
                return L"," + std::to_wstring(count) + L"," + std::to_wstring(count ? sum / count : 0) + L"," + std::to_wstring(peak);
            }
        } credit, queue, write, tunnelOpen, firstData;
        uint64_t slowOpenUs = 0, slowFirstUs = 0, slowEndMs = 0;
        unsigned capacity = 0, pendingPeak = 0, reads = 0, queued = 0;
        std::optional<pw_open_timing_t> slowTiming;
        unsigned synTimed = 0, synRetried = 0, synRetries = 0;
        std::bitset<256> slots;
    } upload_;
    bool sendFrame(MessageType type, const uint8_t* payload = nullptr, size_t length = 0);
    bool sendCommand(MessageType type, const uint8_t* payload, size_t length,
                     std::wstring& error, uint32_t timeoutMs = kCommandTimeoutMs);
    void closeSerial();

    std::atomic<bool> closing_{false};
    std::atomic<bool> open_{false};
    HANDLE serial_ = INVALID_HANDLE_VALUE;
    HANDLE readEvent_ = nullptr;
    HANDLE writeEvents_[2]{};
    bool writing_[2]{};
    std::condition_variable wireCv_;
    std::thread ioThread_;
    std::mutex bulkMu_;
    std::mutex wireMu_;
    mutable std::mutex stateMu_;
    std::mutex controlMu_;
    FrameDecoder decoder_;
    std::condition_variable helloCv_;
    std::condition_variable commandCv_;
    std::condition_variable scanCv_;

    bool lost_ = false;
    std::wstring lostError_;
    std::deque<std::wstring> samples_;
    struct TunnelInfo {
        uint64_t serial = 0;
        std::string host;
        std::string ip;
        uint16_t port = 0;
        bool opened = false;
        std::shared_ptr<ConnectionActivity> activity;
    };
    std::vector<TunnelInfo> tunnels_;
    std::deque<ClosedConnection> closed_;
    inline static std::atomic<uint64_t> nextSerial_{1};
    static constexpr size_t kClosedHistory = 200;
    uint32_t pcBytes_ = 0;
    std::optional<PicoStatus> status_;
    DeviceInfo deviceInfo_;
    uint64_t infoTick_ = 0;
    std::atomic<int> maxTcpData_{static_cast<int>(kMaxTcpData)};
    int maxConnections_ = kDefaultMaxConnections;
    PicoSettings settings_;
    std::vector<std::shared_ptr<PicoStream>> streams_;

    bool helloDone_ = false;
    bool helloOk_ = false;
    WifiResult helloResult_ = WifiResult::Driver;

    uint8_t pendingCommandType_ = 0;
    bool commandPending_ = false;
    bool commandDone_ = false;
    bool commandOk_ = false;
    WifiResult commandResult_ = WifiResult::Driver;

    bool scanActive_ = false;
    bool scanDone_ = false;
    bool scanOk_ = false;
    WifiResult scanResult_ = WifiResult::Driver;
    std::vector<WifiNetwork> scanBuffer_;
};

}  // namespace pw
