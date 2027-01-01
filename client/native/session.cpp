#include "session.h"

#include <algorithm>
#include <chrono>
#include <cwctype>

#include <initguid.h>
#include <setupapi.h>
#include <devguid.h>
#include <devpkey.h>

namespace pw {

namespace {

using Clock = std::chrono::steady_clock;
uint64_t elapsedUs(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
}

constexpr wchar_t kComPrefix[] = L"\\\\.\\";

}  // namespace

std::wstring serialOpenError(const std::wstring& portName, DWORD code) {
    return L"Could not open " + portName + L": " + winErrorText(code);
}

std::vector<SerialPortInfo> listSerialPorts() {
    std::vector<SerialPortInfo> ports;
    HDEVINFO devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return ports;

    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA device{sizeof(device)};
        if (!SetupDiEnumDeviceInfo(devices, index, &device)) break;
        auto readString = [&](const DEVPROPKEY& key, std::wstring& value) {
            wchar_t buffer[512];
            DEVPROPTYPE type = 0;
            DWORD required = 0;
            if (!SetupDiGetDevicePropertyW(devices, &device, &key, &type, reinterpret_cast<PBYTE>(buffer),
                                           sizeof(buffer), &required, 0) ||
                type != DEVPROP_TYPE_STRING) {
                return false;
            }
            value.assign(buffer, wcsnlen(buffer, std::size(buffer)));
            return true;
        };

        SerialPortInfo port;
        HKEY portKey = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (portKey == INVALID_HANDLE_VALUE) continue;
        wchar_t portName[64];
        DWORD portNameBytes = sizeof(portName);
        DWORD portNameType = 0;
        LONG portResult = RegQueryValueExW(portKey, L"PortName", nullptr, &portNameType,
                                           reinterpret_cast<BYTE*>(portName), &portNameBytes);
        RegCloseKey(portKey);
        if (portResult != ERROR_SUCCESS || portNameType != REG_SZ || portNameBytes < sizeof(wchar_t)) continue;
        port.port.assign(portName, wcsnlen(portName, std::size(portName)));
        if (port.port.empty()) continue;
        readString(DEVPKEY_Device_BusReportedDeviceDesc, port.name);

        wchar_t ids[1024];
        DEVPROPTYPE idType = 0;
        DWORD required = 0;
        if (SetupDiGetDevicePropertyW(devices, &device, &DEVPKEY_Device_HardwareIds, &idType,
                                      reinterpret_cast<PBYTE>(ids), sizeof(ids), &required, 0) &&
            idType == DEVPROP_TYPE_STRING_LIST) {
            for (const wchar_t* id = ids; *id != L'\0'; id += wcslen(id) + 1) {
                if (port.name.empty() && wcsstr(id, L"VID_CAFE&PID_0001") != nullptr) {
                    port.isPicoWisp = true;
                    break;
                }
            }
        }
        if (port.name.rfind(L"PicoWisp", 0) == 0) port.isPicoWisp = true;
        if (port.isPicoWisp && port.name.empty()) port.name = L"PicoWisp";
        ports.push_back(std::move(port));
    }
    SetupDiDestroyDeviceInfoList(devices);

    auto numberPart = [](const std::wstring& port) {
        size_t i = 0;
        while (i < port.size() && !std::iswdigit(port[i])) ++i;
        long value = 0;
        while (i < port.size() && std::iswdigit(port[i])) {
            value = value * 10 + (port[i] - L'0');
            ++i;
        }
        return value;
    };
    std::sort(ports.begin(), ports.end(), [&](const SerialPortInfo& a, const SerialPortInfo& b) {
        long na = numberPart(a.port);
        long nb = numberPart(b.port);
        if (na != nb) return na < nb;
        return _wcsicmp(a.port.c_str(), b.port.c_str()) < 0;
    });
    return ports;
}

// ---------------------------------------------------------------------------
// PicoStream

PicoStream::PicoStream(std::weak_ptr<PicoSession> owner, int id) : owner_(owner), id_(id) {}

bool PicoStream::waitOpened(CloseReason* error) {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [&] {
        return opened_ || openFailed_ || remoteClosed_ || linkLost_ || cancelled_;
    });
    if (opened_) return true;
    if (error != nullptr) {
        if (openFailed_) *error = openFailReason_;
        else *error = CloseReason::Aborted;
    }
    return false;
}

void PicoStream::onOpened(int credit) {
    std::lock_guard<std::mutex> lock(mu_);
    if (localClosed_ || remoteClosed_ || linkLost_ || cancelled_) return;
    if (credit > 0) credit_ += credit;
    opened_ = true;
    cv_.notify_all();
}

void PicoStream::addCredit(int amount) {
    if (amount <= 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (remoteClosed_ || localClosed_ || linkLost_ || cancelled_) return;
    credit_ += amount;
    cv_.notify_all();
}

void PicoStream::onData(std::vector<uint8_t>&& data) {
    if (data.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (remoteClosed_ || localClosed_ || linkLost_ || cancelled_) return;
    incoming_.push_back(std::move(data));
    cv_.notify_all();
}

void PicoStream::onRemoteClosed(CloseReason reason) {
    std::lock_guard<std::mutex> lock(mu_);
    if (remoteClosed_ || linkLost_) return;
    if (!opened_) {
        openFailed_ = true;
        openFailReason_ = reason;
    }
    remoteClosed_ = true;
    closeReason_ = reason;
    cv_.notify_all();
}

void PicoStream::onLinkLost() {
    std::lock_guard<std::mutex> lock(mu_);
    if (remoteClosed_ || linkLost_) return;
    if (!opened_) {
        openFailed_ = true;
        openFailReason_ = CloseReason::Aborted;
    }
    linkLost_ = true;
    cv_.notify_all();
}

int PicoStream::read(uint8_t* buffer, int length, CloseReason* error) {
    if (length <= 0) return 0;
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        if (cancelled_) return 0;
        if (currentOffset_ < current_.size()) {
            size_t available = current_.size() - currentOffset_;
            size_t count = std::min(static_cast<size_t>(length), available);
            std::copy_n(current_.data() + currentOffset_, count, buffer);
            currentOffset_ += count;
            if (currentOffset_ == current_.size()) {
                current_.clear();
                currentOffset_ = 0;
            }
            consumed_ += static_cast<uint16_t>(count);
            if (consumed_ >= kDownloadWindow / 4 && !remoteClosed_ && !linkLost_ && !localClosed_) {
                uint8_t payload[3] = {static_cast<uint8_t>(id_)};
                writeLE16(payload + 1, consumed_);
                consumed_ = 0;
                lock.unlock();
                if (auto owner = owner_.lock()) {
                    owner->writeFrames(encodeFrame(MessageType::TcpConsumed, payload, sizeof(payload)), this);
                }
            }
            return static_cast<int>(count);
        }
        if (!incoming_.empty()) {
            current_ = std::move(incoming_.front());
            incoming_.pop_front();
            currentOffset_ = 0;
            continue;
        }
        if (linkLost_) {
            if (error != nullptr) *error = CloseReason::Aborted;
            return -1;
        }
        if (remoteClosed_) {
            if (closeReason_ != CloseReason::Normal) {
                if (error != nullptr) *error = closeReason_;
                return -1;
            }
            return 0;
        }
        if (localClosed_) return 0;
        cv_.wait(lock);
    }
}

bool PicoStream::write(const uint8_t* data, size_t length, CloseReason* error) {
    if (length == 0) return true;
    std::lock_guard<std::mutex> writeLock(writeMu_);
    auto owner = owner_.lock();
    if (!owner) {
        if (error) *error = CloseReason::Aborted;
        return false;
    }
    struct ActiveWrite {
        std::atomic<unsigned>& count;
        explicit ActiveWrite(std::atomic<unsigned>& n) : count(n) { ++count; }
        ~ActiveWrite() { --count; }
    } active(owner->uploading_);
    size_t offset = 0;
    while (offset < length) {
        int take = 0;
        uint64_t waited = 0;
        {
            std::unique_lock<std::mutex> lock(mu_);
            bool stalled = credit_ <= 0;
            auto begin = Clock::now();
            cv_.wait(lock, [&] {
                return cancelled_ || linkLost_ || remoteClosed_ || localClosed_ || credit_ > 0;
            });
            if (cancelled_ || localClosed_) {
                if (error != nullptr) *error = CloseReason::Aborted;
                return false;
            }
            if (linkLost_) {
                if (error != nullptr) *error = CloseReason::Aborted;
                return false;
            }
            if (remoteClosed_) {
                if (error != nullptr) *error = closeReason_;
                return false;
            }
            if (stalled) waited = elapsedUs(begin, Clock::now());
            take = static_cast<int>(std::min({static_cast<size_t>(credit_),
                                              length - offset,
                                              uploadBurst(owner->uploading_.load(), owner->maxTcpData())}));
            credit_ -= take;
        }
        if (waited) {
            std::lock_guard<std::mutex> lock(owner->stateMu_);
            owner->upload_.credit.add(waited);
        }
        auto batch = encodeTcpBatch(id_, data + offset, static_cast<size_t>(take), owner->maxTcpData());
        if (!owner->writeFrames(batch, this, true)) {
            if (error != nullptr) *error = CloseReason::Aborted;
            return false;
        }
        offset += static_cast<size_t>(take);
    }
    return true;
}

void PicoStream::finishUpload() {
    if (auto owner = owner_.lock()) {
        uint8_t id = static_cast<uint8_t>(id_);
        owner->writeFrames(encodeFrame(MessageType::TcpFin, &id, 1), this);
    }
}

void PicoStream::close() {
    bool sendClose = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (localClosed_) return;
        localClosed_ = true;
        sendClose = !remoteClosed_ && !linkLost_;
        cv_.notify_all();
    }
    if (sendClose) {
        if (auto owner = owner_.lock()) {
            uint8_t id = static_cast<uint8_t>(id_);
            owner->writeFrames(encodeFrame(MessageType::TcpClose, &id, 1), this);
        }
    }
}

void PicoStream::cancel() {
    std::lock_guard<std::mutex> lock(mu_);
    cancelled_ = true;
    cv_.notify_all();
}

// ---------------------------------------------------------------------------
// PicoSession

PicoSession::PicoSession() : streams_(kDefaultMaxConnections) {}

PicoSession::~PicoSession() {
    onStatus = nullptr;
    onLost = nullptr;
    close();
}

void PicoSession::recordUploadQueue(unsigned capacity, unsigned pending) {
    std::lock_guard<std::mutex> lock(stateMu_);
    upload_.capacity = std::max(upload_.capacity, capacity);
    upload_.pendingPeak = std::max(upload_.pendingPeak, pending);
    ++upload_.reads;
    if (pending) ++upload_.queued;
}

std::wstring PicoSession::performanceReport(uint64_t after, bool header) const {
    std::lock_guard<std::mutex> lock(stateMu_);
    if (samples_.empty()) return {};
#define PW_COLUMN(name) L"," L## #name
    std::wstring text = L"pc_ms,pc_B" PW_PERF_FIELDS(PW_COLUMN)
        L",up_slots,credit_n,credit_avg_us,credit_max_us,wire_n,wire_avg_us,wire_max_us,write_n,write_avg_us,write_max_us,rcvbuf_B,pending_peak_B,queue_samples,nonempty_samples"
        L",open_n,open_avg_us,open_max_us,first_n,first_avg_us,first_max_us,slow_open_us,slow_first_us,slow_end_ms,slow_syn_us,slow_notify_us,slow_dequeue_us,slow_ahead_B,slow_syn_retries,syn_timed_n,syn_retried_n,syn_retries\r\n";
#undef PW_COLUMN
    if (!header) text.clear();
    size_t prefix = text.size();
    for (const auto& row : samples_) {
        if (wcstoull(row.c_str(), nullptr, 10) > after) text += row;
    }
    if (text.size() == prefix) return {};
    return text;
}

DeviceInfo PicoSession::deviceInfo() const {
    std::lock_guard<std::mutex> lock(stateMu_);
    auto info = deviceInfo_;
    if (!info.version.empty()) info.uptime += static_cast<uint32_t>((GetTickCount64() - infoTick_) / 1000);
    return info;
}

std::optional<PicoStatus> PicoSession::status() const {
    std::lock_guard<std::mutex> lock(stateMu_);
    return status_;
}

int PicoSession::maxConnections() const {
    std::lock_guard<std::mutex> lock(stateMu_);
    return maxConnections_;
}

PicoSettings PicoSession::settings() const {
    std::lock_guard<std::mutex> lock(stateMu_);
    return settings_;
}

void PicoSession::closeSerial() {
    HANDLE handle = serial_;
    if (handle == INVALID_HANDLE_VALUE) return;
    {
        std::lock_guard<std::mutex> lock(wireMu_);
        CancelIoEx(handle, nullptr);
    }
    wireCv_.notify_all();
    if (ioThread_.joinable() && ioThread_.get_id() != std::this_thread::get_id()) {
        ioThread_.join();
    }
    {
        std::unique_lock<std::mutex> lock(wireMu_);
        wireCv_.wait(lock, [&] { return !writing_[0] && !writing_[1]; });
        if (serial_ != INVALID_HANDLE_VALUE) {
            CloseHandle(serial_);
            serial_ = INVALID_HANDLE_VALUE;
        }
        if (readEvent_ != nullptr) {
            CloseHandle(readEvent_);
            readEvent_ = nullptr;
        }
        for (auto& event : writeEvents_) {
            CloseHandle(event);
            event = nullptr;
        }
    }
}

bool PicoSession::open(const std::wstring& portName, int& maxConnectionsOut,
                       std::wstring& error) {
    if (open_.load()) {
        error = L"Serial port is already open.";
        return false;
    }
    if (portName.empty()) {
        error = L"No serial port specified.";
        return false;
    }
    std::wstring path = kComPrefix + portName;
    // Synchronous reads keep the serial driver busy waiting for input and delay
    // every concurrent WriteFile by hundreds of milliseconds.  Overlapped I/O
    // lets control frames and TCP upload data leave the PC while a read is pending.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = serialOpenError(portName, GetLastError());
        return false;
    }
    HANDLE readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (readEvent == nullptr) {
        error = serialOpenError(portName, GetLastError());
        CloseHandle(handle);
        return false;
    }
    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(handle, &dcb)) {
        error = serialOpenError(portName, GetLastError());
        CloseHandle(readEvent);
        CloseHandle(handle);
        return false;
    }
    dcb.BaudRate = CBR_115200;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    if (!SetCommState(handle, &dcb)) {
        error = serialOpenError(portName, GetLastError());
        CloseHandle(readEvent);
        CloseHandle(handle);
        return false;
    }
    for (auto& event : writeEvents_) {
        event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event) {
            error = serialOpenError(portName, GetLastError());
            if (writeEvents_[0]) CloseHandle(writeEvents_[0]);
            writeEvents_[0] = nullptr;
            CloseHandle(readEvent);
            CloseHandle(handle);
            return false;
        }
    }
    SetupComm(handle, 4096, 4096);
    PurgeComm(handle, PURGE_RXCLEAR | PURGE_TXCLEAR);
    COMMTIMEOUTS timeouts{};
    timeouts.ReadIntervalTimeout = MAXDWORD;
    timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
    timeouts.ReadTotalTimeoutConstant = 250;
    timeouts.WriteTotalTimeoutMultiplier = 0;
    timeouts.WriteTotalTimeoutConstant = 2000;
    SetCommTimeouts(handle, &timeouts);
    EscapeCommFunction(handle, SETDTR | SETRTS);

    {
        std::lock_guard<std::mutex> lock(stateMu_);
        lost_ = false;
        lostError_.clear();
        deviceInfo_ = {};
        samples_.clear();
        upload_ = {};
        pcBytes_ = 0;
        status_.reset();
        streams_.assign(static_cast<size_t>(maxConnections_), nullptr);
        tunnels_.clear();
        maxTcpData_.store(static_cast<int>(kMaxTcpData));
        maxConnections_ = kDefaultMaxConnections;
        settings_ = PicoSettings{};
        helloDone_ = false;
        helloOk_ = false;
        commandPending_ = false;
        commandDone_ = false;
        scanActive_ = false;
        scanDone_ = false;
        scanOk_ = false;
        scanBuffer_.clear();
    }
    decoder_ = FrameDecoder();
    serial_ = handle;
    readEvent_ = readEvent;

    closing_.store(false);
    open_.store(true);
    ioThread_ = std::thread(&PicoSession::ioLoop, this);

    sendFrame(MessageType::Hello);
    std::unique_lock<std::mutex> lock(stateMu_);
    bool replied = helloCv_.wait_for(lock, std::chrono::milliseconds(kHelloTimeoutMs),
                                     [&] { return helloDone_ || lost_; });
    if (lost_ || !replied) {
        error = lost_ ? (lostError_.empty() ? L"PicoWisp is not connected." : lostError_)
                      : L"PicoWisp did not answer the handshake.";
        lock.unlock();
        close();
        return false;
    }
    if (!helloOk_) {
        error = wifiResultText(helloResult_);
        lock.unlock();
        close();
        return false;
    }
    maxConnectionsOut = maxConnections_;
    lock.unlock();
    sendFrame(MessageType::GetStatus);
    return true;
}

void PicoSession::close() {
    closing_.store(true);
    open_.store(false);
    closeSerial();
    handleLost(L"PicoWisp serial connection closed.");
}

void PicoSession::ioLoop() {
    std::vector<uint8_t> buffer(4096), ready(4096);
    DWORD readyCount = 0;
    HANDLE serial = serial_;
    HANDLE readEvent = readEvent_;
    while (!closing_.load()) {
        ResetEvent(readEvent);
        OVERLAPPED overlapped{};
        overlapped.hEvent = readEvent;
        DWORD count = 0;
        BOOL ok = ReadFile(serial, buffer.data(), static_cast<DWORD>(buffer.size()), &count,
                           &overlapped);
        const bool pending = !ok && GetLastError() == ERROR_IO_PENDING;
        // Decode the previous block while the driver fills the next one. Only one read is outstanding.
        if (readyCount) {
            decoder_.feed(ready.data(), readyCount, [this](MessageType type, const std::vector<uint8_t>& payload) {
                processFrame(type, payload);
            });
        }
        if (pending) {
            // A close may have cancelled I/O just before ReadFile was submitted.
            if (closing_.load()) CancelIoEx(serial, &overlapped);
            ok = GetOverlappedResult(serial, &overlapped, &count, TRUE);
        }
        if (!ok) {
            if (closing_.load()) return;
            handleLost(L"Serial connection lost.");
            return;
        }
        readyCount = count;
        ready.swap(buffer);
    }
}

bool PicoSession::sendFrame(MessageType type, const uint8_t* payload, size_t length) {
    return writeFrames(encodeFrame(type, payload, length));
}

bool PicoSession::writeFrames(const std::vector<uint8_t>& frame, const PicoStream* stream, bool upload) {
    auto queued = Clock::now(), started = queued, finished = queued;
    bool ok = false;
    {
        // Let only one bulk writer compete with control frames and small requests.
        std::unique_lock<std::mutex> bulk(bulkMu_, std::defer_lock);
        if (upload && frame.size() > kMaxPayload + kOverhead) bulk.lock();
        std::unique_lock<std::mutex> lock(wireMu_);
        wireCv_.wait(lock, [&] { return !writing_[0] || !writing_[1] || !open_.load(); });
        // A replacement's OPEN must acquire wireMu_ after this identity check and submission.
        if (stream) {
            std::lock_guard<std::mutex> state(stateMu_);
            size_t id = stream->id_;
            if (id >= streams_.size() || streams_[id].get() != stream) return false;
        }
        if (open_.load() && !closing_.load() && serial_ != INVALID_HANDLE_VALUE) {
            // Submit in wire order, but let another stream queue while this write completes.
            int slot = writing_[0] ? 1 : 0;
            writing_[slot] = true;
            OVERLAPPED overlapped{};
            overlapped.hEvent = writeEvents_[slot];
            ResetEvent(overlapped.hEvent);
            DWORD written = 0;
            started = Clock::now();
            ok = WriteFile(serial_, frame.data(), static_cast<DWORD>(frame.size()), &written, &overlapped);
            if (!ok && GetLastError() == ERROR_IO_PENDING) {
                lock.unlock();
                if (bulk.owns_lock()) bulk.unlock();
                ok = GetOverlappedResult(serial_, &overlapped, &written, TRUE);
                finished = Clock::now();
                lock.lock();
            } else {
                finished = Clock::now();
            }
            ok = ok && written == frame.size();
            writing_[slot] = false;
            lock.unlock();
            wireCv_.notify_all();
        }
    }
    if (ok && upload) {
        std::lock_guard<std::mutex> lock(stateMu_);
        upload_.slots.set(stream->id_);
        upload_.queue.add(elapsedUs(queued, started));
        upload_.write.add(elapsedUs(started, finished));
    }
    if (!ok) {
        handleLost(L"Could not write to the PicoWisp serial port.");
        return false;
    }
    return true;
}

void PicoSession::handleLost(const std::wstring& error) {
    std::vector<std::shared_ptr<PicoStream>> streams;
    std::function<void(const std::wstring&)> lostCallback;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(stateMu_);
        if (lost_) return;
        lost_ = true;
        open_.store(false);
        lostError_ = error;
        deviceInfo_ = {};
        samples_.clear();
        upload_ = {};
        pcBytes_ = 0;
        status_.reset();
        helloDone_ = true;
        commandDone_ = true;
        scanDone_ = true;
        scanActive_ = false;
        scanOk_ = false;
        commandPending_ = false;
        streams.swap(streams_);
        streams_.assign(static_cast<size_t>(maxConnections_), nullptr);
        for (size_t i = 0; i < tunnels_.size(); ++i) rememberClosed(i);
        tunnels_.clear();
        notify = true;
        lostCallback = onLost;
    }
    helloCv_.notify_all();
    commandCv_.notify_all();
    scanCv_.notify_all();
    for (auto& stream : streams) {
        if (stream) stream->onLinkLost();
    }
    if (notify && lostCallback) lostCallback(error);
}

void PicoSession::processFrame(MessageType type, const std::vector<uint8_t>& p) {
    PicoStatus statusEvent;
    bool haveStatus = false;
    std::function<void(const PicoStatus&)> statusCallback;
    std::shared_ptr<PicoStream> openedStream;
    int openedCredit = 0;
    std::shared_ptr<PicoStream> dataStream;
    std::vector<uint8_t> outgoingData;
    std::shared_ptr<PicoStream> creditStream;
    int addedCredit = 0;
    std::shared_ptr<PicoStream> closedStream;
    CloseReason closedReason = CloseReason::Normal;
    {
        std::lock_guard<std::mutex> lock(stateMu_);
        if (lost_) return;
        switch (type) {
            case MessageType::HelloReply:
                if (!helloDone_ && p.size() >= 3) {
                    int maxPayload = readLE16(p.data());
                    if (maxPayload < 16 || maxPayload > static_cast<int>(kMaxPayload)) break;
                    PicoSettings settings;
                    if (!decodeSettings(p.data() + 2, p.size() - 2, settings)) break;
                    maxTcpData_.store(maxPayload - 1);
                    maxConnections_ = settings.values.max_connections;
                    settings_ = settings;
                    streams_.assign(static_cast<size_t>(maxConnections_), nullptr);
                    tunnels_.assign(static_cast<size_t>(maxConnections_), {});
                    helloDone_ = true;
                    helloOk_ = true;
                    helloCv_.notify_all();
                }
                break;
            case MessageType::Profiles:
                deviceInfo_.profiles = decodeProfiles(p);
                break;
            case MessageType::Health:
                deviceInfo_.health = decodeHealth(p);
                break;
            case MessageType::DeviceInfo:
                deviceInfo_ = decodeDeviceInfo(p);
                infoTick_ = GetTickCount64();
                break;
            case MessageType::Perf: {
                auto row = perfRow(p, &deviceInfo_.peaks);
                if (row.empty()) break;
                row += L"," + std::to_wstring(upload_.slots.count()) + upload_.credit.csv() + upload_.queue.csv() + upload_.write.csv();
                row += L"," + std::to_wstring(upload_.capacity) + L"," + std::to_wstring(upload_.pendingPeak) +
                       L"," + std::to_wstring(upload_.reads) + L"," + std::to_wstring(upload_.queued);
                row += upload_.tunnelOpen.csv() + upload_.firstData.csv() + L"," + std::to_wstring(upload_.slowOpenUs) +
                       L"," + std::to_wstring(upload_.slowFirstUs) + L"," + std::to_wstring(upload_.slowEndMs);
                if (upload_.slowTiming) {
                    const auto& t = *upload_.slowTiming;
                    row += L"," + std::to_wstring(t.handshake_us) + L"," + std::to_wstring(t.notify_us) +
                           L"," + std::to_wstring(t.dequeue_us) + L"," + std::to_wstring(t.ahead_bytes) +
                           L"," + std::to_wstring(t.syn_retries);
                } else row += L",,,,,";
                row += L"," + std::to_wstring(upload_.synTimed) + L"," + std::to_wstring(upload_.synRetried) +
                       L"," + std::to_wstring(upload_.synRetries);
                upload_ = {};
                samples_.push_back(std::to_wstring(GetTickCount64()) + L"," + std::to_wstring(pcBytes_) + row + L"\r\n");
                pcBytes_ = 0;
                if (samples_.size() > 30) samples_.pop_front();
                break;
            }
            case MessageType::Settings:
                if (decodeSettings(p.data(), p.size(), settings_)) maxConnections_ = settings_.values.max_connections;
                break;
            case MessageType::Status:
                if (p.size() >= 6) {
                    size_t ssidLen = p[4];
                    if (p.size() >= 6 + ssidLen) {
                        size_t ipLenIndex = 5 + ssidLen;
                        size_t ipLen = p[ipLenIndex];
                        if (p.size() == ipLenIndex + 1 + ipLen) {
                            PicoStatus s;
                            s.state = static_cast<WifiState>(p[0]);
                            s.error = static_cast<WifiError>(p[1]);
                            s.rssi = static_cast<int16_t>(readLE16(p.data() + 2));
                            s.ssid.assign(reinterpret_cast<const char*>(p.data() + 5), ssidLen);
                            s.ip.assign(reinterpret_cast<const char*>(p.data() + ipLenIndex + 1), ipLen);
                            status_ = s;
                            statusEvent = std::move(s);
                            haveStatus = true;
                            statusCallback = onStatus;
                        }
                    }
                }
                break;
            case MessageType::ScanResult:
                if (scanActive_) {
                    WifiNetwork network;
                    if (decodeNetwork(p.data(), p.size(), network)) scanBuffer_.push_back(std::move(network));
                }
                break;
            case MessageType::ScanDone:
                if (scanActive_) {
                    if (p.size() == 1 && p[0] == scanBuffer_.size()) {
                        scanOk_ = true;
                    } else {
                        scanOk_ = false;
                        scanResult_ = WifiResult::Invalid;
                    }
                    scanDone_ = true;
                    scanCv_.notify_all();
                }
                break;
            case MessageType::CmdResult:
                if (p.size() == 2) {
                    uint8_t request = p[0];
                    WifiResult result = static_cast<WifiResult>(p[1]);
                    if (commandPending_ && request == pendingCommandType_ && !commandDone_) {
                        commandDone_ = true;
                        commandOk_ = result == WifiResult::Ok;
                        commandResult_ = result;
                        commandCv_.notify_all();
                    } else if (scanActive_ && request == static_cast<uint8_t>(MessageType::WifiScan) &&
                               !scanDone_) {
                        scanDone_ = true;
                        scanOk_ = false;
                        scanResult_ = result;
                        scanCv_.notify_all();
                    } else if (request == static_cast<uint8_t>(MessageType::Hello) && !helloDone_) {
                        helloDone_ = true;
                        helloOk_ = false;
                        helloResult_ = result;
                        helloCv_.notify_all();
                    }
                }
                break;
            case MessageType::OpenTiming: {
                pw_open_timing_t timing{};
                if (decodeOpenTiming(p, timing) && timing.id < streams_.size()) {
                    auto& stream = streams_[timing.id];
                    if (stream && stream->openedAt_ != Clock::time_point{}) stream->openTiming_ = timing;
                }
                break;
            }
            case MessageType::TcpOpened:
                if (p.size() == 3) {
                    int id = p[0];
                    if (id < static_cast<int>(streams_.size())) {
                        openedStream = streams_[id];
                        if (openedStream) {
                            openedStream->openedAt_ = Clock::now();
                            upload_.tunnelOpen.add(elapsedUs(openedStream->created_, openedStream->openedAt_));
                        }
                        if (id < static_cast<int>(tunnels_.size())) tunnels_[id].opened = openedStream != nullptr;
                        openedCredit = readLE16(p.data() + 1);
                    }
                }
                break;
            case MessageType::TcpTarget:
                if (auto target = decodeTcpTarget(p); target && target->id < tunnels_.size() && streams_[target->id]) {
                    tunnels_[target->id].ip = std::move(target->ip);
                    tunnels_[target->id].port = target->port;
                }
                break;
            case MessageType::TcpDataOut:
                if (p.size() >= 2) pcBytes_ += static_cast<uint32_t>(p.size() - 1);
                if (p.size() >= 2) {
                    int id = p[0];
                    if (id < static_cast<int>(streams_.size())) {
                        dataStream = streams_[id];
                        if (dataStream && dataStream->openedAt_ != Clock::time_point{}) {
                            auto opened = dataStream->openedAt_;
                            dataStream->openedAt_ = {};
                            auto first = elapsedUs(opened, Clock::now());
                            auto setup = elapsedUs(dataStream->created_, opened);
                            upload_.firstData.add(first);
                            // Count once per first frame, in the same interval as the coverage denominator.
                            if (dataStream->openTiming_) {
                                auto retries = dataStream->openTiming_->syn_retries;
                                ++upload_.synTimed;
                                if (retries) ++upload_.synRetried;
                                upload_.synRetries += retries;
                            }
                            // Keep both phases from the same tunnel, even across sample boundaries.
                            if (setup + first >= upload_.slowOpenUs + upload_.slowFirstUs) {
                                upload_.slowTiming = dataStream->openTiming_;
                                upload_.slowOpenUs = setup;
                                upload_.slowFirstUs = first;
                                upload_.slowEndMs = GetTickCount64();
                            }
                        }
                        outgoingData.assign(p.begin() + 1, p.end());
                    }
                }
                break;
            case MessageType::TcpCredit:
                if (p.size() == 3) {
                    int id = p[0];
                    if (id < static_cast<int>(streams_.size())) {
                        creditStream = streams_[id];
                        addedCredit = readLE16(p.data() + 1);
                    }
                }
                break;
            case MessageType::TcpClosed:
                if (p.size() == 2) {
                    int id = p[0];
                    if (id < static_cast<int>(streams_.size())) {
                        closedStream = std::move(streams_[id]);
                        streams_[id].reset();
                        if (id < static_cast<int>(tunnels_.size())) rememberClosed(static_cast<size_t>(id));
                    }
                    closedReason = static_cast<CloseReason>(p[1]);
                }
                break;
            default:
                break;
        }
    }
    if (haveStatus && statusCallback) statusCallback(statusEvent);
    if (openedStream) openedStream->onOpened(openedCredit);
    if (dataStream) dataStream->onData(std::move(outgoingData));
    if (creditStream) creditStream->addCredit(addedCredit);
    if (closedStream) closedStream->onRemoteClosed(closedReason);
}

bool PicoSession::sendCommand(MessageType type, const uint8_t* payload, size_t length,
                              std::wstring& error, uint32_t timeoutMs) {
    std::lock_guard<std::mutex> controlLock(controlMu_);
    {
        std::lock_guard<std::mutex> lock(stateMu_);
        if (lost_ || !open_.load()) {
            error = lost_ && !lostError_.empty() ? lostError_ : L"PicoWisp is not connected.";
            return false;
        }
        pendingCommandType_ = static_cast<uint8_t>(type);
        commandPending_ = true;
        commandDone_ = false;
        commandOk_ = false;
        commandResult_ = WifiResult::Driver;
    }
    if (!sendFrame(type, payload, length)) {
        error = L"Could not write to the PicoWisp serial port.";
        std::lock_guard<std::mutex> lock(stateMu_);
        if (commandPending_ && pendingCommandType_ == static_cast<uint8_t>(type)) commandPending_ = false;
        return false;
    }
    std::unique_lock<std::mutex> lock(stateMu_);
    bool replied = commandCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return commandDone_ || lost_;
    });
    bool ok = false;
    if (lost_) {
        error = lostError_.empty() ? L"PicoWisp is not connected." : lostError_;
    } else if (!replied) {
        error = L"PicoWisp did not answer the command in time.";
    } else if (commandOk_) {
        ok = true;
    } else {
        error = wifiResultText(commandResult_);
    }
    if (commandPending_ && pendingCommandType_ == static_cast<uint8_t>(type)) {
        commandPending_ = false;
    }
    return ok;
}

bool PicoSession::requestBootsel() {
    return sendFrame(MessageType::Bootsel, reinterpret_cast<const uint8_t*>("BOOTSEL"), 7);
}

bool PicoSession::requestStatus() {
    return sendFrame(MessageType::GetStatus);
}

bool PicoSession::setDeviceSettings(const device_settings_t& values, bool forget, std::wstring& error) {
    if (!pw_settings_valid(&values)) {
        error = L"Invalid Pico settings.";
        return false;
    }
    auto payload = encodeSettings(values, forget);
    if (!sendCommand(MessageType::SetSettings, payload.data(), payload.size(), error)) return false;
    std::lock_guard<std::mutex> lock(stateMu_);
    settings_.values = values;
    maxConnections_ = values.max_connections;
    return true;
}

bool PicoSession::connectWifi(const std::string& ssid, const std::string& password, bool requireSaved,
                              std::wstring& error, int slot) {
    if (ssid.find('\0') != std::string::npos || password.find('\0') != std::string::npos) {
        error = L"Wi-Fi name and password cannot contain NUL characters.";
        return false;
    }
    if (ssid.empty() || ssid.size() > 32) {
        error = L"Wi-Fi name must be 1-32 bytes.";
        return false;
    }
    if (!password.empty() && (password.size() < 8 || password.size() > 64)) {
        error = L"Password must be empty or 8-64 bytes.";
        return false;
    }
    if (slot < 0 || slot >= static_cast<int>(PW_PROFILE_COUNT)) {
        error = L"Invalid Wi-Fi slot.";
        return false;
    }
    auto payload = encodeWifiConnect(ssid, password, requireSaved, slot);
    return sendCommand(MessageType::WifiConnect, payload.data(), payload.size(), error);
}

bool PicoSession::disconnectWifi(std::wstring& error) {
    return sendCommand(MessageType::WifiDisconnect, nullptr, 0, error);
}

bool PicoSession::scanNetworks(std::vector<WifiNetwork>& networks, std::wstring& error) {
    std::lock_guard<std::mutex> controlLock(controlMu_);
    {
        std::lock_guard<std::mutex> lock(stateMu_);
        if (lost_ || !open_.load()) {
            error = lost_ && !lostError_.empty() ? lostError_ : L"PicoWisp is not connected.";
            return false;
        }
        scanActive_ = true;
        scanDone_ = false;
        scanOk_ = false;
        scanResult_ = WifiResult::Driver;
        scanBuffer_.clear();
    }
    if (!sendFrame(MessageType::WifiScan)) {
        std::lock_guard<std::mutex> lock(stateMu_);
        scanActive_ = false;
        error = L"Could not write to the PicoWisp serial port.";
        return false;
    }
    std::unique_lock<std::mutex> lock(stateMu_);
    bool replied = scanCv_.wait_for(lock, std::chrono::milliseconds(kScanTimeoutMs), [&] {
        return scanDone_ || lost_;
    });
    bool ok = false;
    if (lost_) {
        error = lostError_.empty() ? L"PicoWisp is not connected." : lostError_;
    } else if (!replied) {
        error = L"Wi-Fi scan timed out.";
    } else if (scanOk_) {
        networks = scanBuffer_;
        ok = true;
    } else {
        error = wifiResultText(scanResult_);
    }
    scanActive_ = false;
    scanBuffer_.clear();
    return ok;
}

void PicoSession::closeConnections(const std::vector<uint64_t>& serials) {
    std::vector<std::shared_ptr<PicoStream>> closing;
    {
        std::lock_guard<std::mutex> lock(stateMu_);
        for (size_t i = 0; i < tunnels_.size() && i < streams_.size(); ++i) {
            const auto& tunnel = tunnels_[i];
            if (!streams_[i] || !tunnel.opened ||
                std::find(serials.begin(), serials.end(), tunnel.serial) == serials.end()) continue;
            if (tunnel.activity) tunnel.activity->closeRequested = true;
            closing.push_back(streams_[i]);
        }
    }
    for (const auto& stream : closing) {
        stream->cancel();
        stream->close();
    }
}

std::shared_ptr<IByteStream> PicoSession::connect(const std::string& host, uint16_t port,
                                                   CloseReason* error,
                                                   const std::atomic<bool>* cancel) {
    auto setError = [&](CloseReason reason) {
        if (error != nullptr) *error = reason;
    };
    if (host.empty() || host.size() > 255 || port == 0) {
        setError(CloseReason::Invalid);
        return nullptr;
    }
    for (unsigned char c : host) {
        if (c <= 0x20 || c > 0x7E) {
            setError(CloseReason::Invalid);
            return nullptr;
        }
    }
    std::shared_ptr<PicoStream> stream;
    int id = -1;
    {
        std::lock_guard<std::mutex> lock(stateMu_);
        if (lost_ || !open_.load()) {
            setError(CloseReason::NoWifi);
            return nullptr;
        }
        int limit = std::min(static_cast<int>(streams_.size()), maxConnections_);
        for (int i = 0; i < limit; ++i) {
            if (!streams_[i]) {
                id = i;
                break;
            }
        }
        if (id < 0) {
            setError(CloseReason::Aborted);
            return nullptr;
        }
        stream = std::make_shared<PicoStream>(weak_from_this(), id);
        streams_[id] = stream;
        if (static_cast<size_t>(id) >= tunnels_.size()) tunnels_.resize(static_cast<size_t>(maxConnections_));
        tunnels_[id] = {nextSerial_.fetch_add(1, std::memory_order_relaxed), host, {}, port, false};
    }
    // Firmware reads the host as a NUL-terminated field; the trailing byte is part of the frame.
    std::vector<uint8_t> payload(5 + host.size());
    payload[0] = static_cast<uint8_t>(id);
    writeLE16(payload.data() + 1, port);
    payload[3] = static_cast<uint8_t>(host.size());
    std::copy(host.begin(), host.end(), payload.begin() + 4);
    payload[4 + host.size()] = 0;
    if (!writeFrames(encodeFrame(MessageType::TcpOpen, payload.data(), payload.size()), stream.get())) {
        // The stream stays in the table until the firmware's close frame or link loss.
        if (cancel != nullptr && cancel->load()) stream->cancel();
        setError(CloseReason::Aborted);
        return nullptr;
    }

    int timeout = connectTimeout.load();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout ? timeout : 2 * settings().values.tcp_seconds + 2);
    bool opened = false;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(stream->mu_);
            if (stream->opened_) {
                opened = true;
                break;
            }
            if (stream->openFailed_ || stream->remoteClosed_ || stream->linkLost_ ||
                stream->cancelled_) {
                if (error != nullptr) *error = stream->openFailed_ ? stream->openFailReason_
                                                                  : CloseReason::Aborted;
                break;
            }
            if (cancel != nullptr && cancel->load()) {
                lock.unlock();
                stream->cancel();
                stream->close();
                setError(CloseReason::Aborted);
                return nullptr;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                lock.unlock();
                stream->close();
                setError(CloseReason::Timeout);
                return nullptr;
            }
            stream->cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(50)));
        }
    }
    if (!opened) {
        stream->close();
        return nullptr;
    }
    return stream;
}

void PicoSession::attachActivity(const IByteStream* stream, std::shared_ptr<ConnectionActivity> activity) {
    std::lock_guard<std::mutex> lock(stateMu_);
    for (size_t i = 0; i < tunnels_.size() && i < streams_.size(); ++i) {
        if (streams_[i].get() == stream) {
            tunnels_[i].activity = std::move(activity);
            return;
        }
    }
}

ActiveConnection PicoSession::snapshotConnection(size_t id, const TunnelInfo& tunnel) const {
    ActiveConnection connection;
    connection.id = static_cast<uint8_t>(id);
    connection.serial = tunnel.serial;
    connection.host = tunnel.host;
    connection.ip = tunnel.ip;
    connection.port = tunnel.port;
    if (const auto& activity = tunnel.activity) {
        connection.protocol = activity->protocol.load(std::memory_order_relaxed);
        connection.localAddress = activity->localAddress;
        connection.processName = activity->processName;
        connection.processPath = activity->processPath;
        connection.startedAt = activity->startedAt;
        connection.bytesUp = activity->bytesUp.load(std::memory_order_relaxed);
        connection.bytesDown = activity->bytesDown.load(std::memory_order_relaxed);
    }
    return connection;
}

void PicoSession::rememberClosed(size_t id) {
    if (id >= tunnels_.size()) return;
    if (tunnels_[id].opened) {
        closed_.push_back({snapshotConnection(id, tunnels_[id]), std::chrono::system_clock::now()});
        if (closed_.size() > kClosedHistory) closed_.pop_front();
    }
    tunnels_[id] = {};
}

std::vector<ActiveConnection> PicoSession::activeConnections() const {
    std::lock_guard<std::mutex> lock(stateMu_);
    std::vector<ActiveConnection> result;
    for (size_t i = 0; i < tunnels_.size() && i < streams_.size(); ++i) {
        if (!streams_[i] || !tunnels_[i].opened) continue;
        result.push_back(snapshotConnection(i, tunnels_[i]));
    }
    return result;
}

std::vector<ClosedConnection> PicoSession::closedConnections() const {
    std::lock_guard<std::mutex> lock(stateMu_);
    return {closed_.begin(), closed_.end()};
}

}  // namespace pw
