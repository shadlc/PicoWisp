#pragma once

#include "protocol_detect.h"
#include "streams.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <winsock2.h>

namespace pw {

class ProxyServer {
public:
    using LogCallback = std::function<void(const std::wstring&)>;

    ProxyServer(std::shared_ptr<ITunnelConnector> connector, uint16_t port = 7890,
                LogCallback log = {}, std::string bindAddress = "127.0.0.1");
    ~ProxyServer();

    ProxyServer(const ProxyServer&) = delete;
    ProxyServer& operator=(const ProxyServer&) = delete;

    std::function<void(unsigned, unsigned)> onUploadQueue;
    unsigned clientLimit = 128;
    int idleSeconds = 0;
    // The built-in browser's listener reports the client executable instead of its WebView2 subprocesses.
    bool attributeToSelf = false;
    void start();
    void stop();

    uint16_t port() const { return port_; }
    const std::string& bindAddress() const { return bindAddress_; }
    bool isRunning() const { return running_.load(); }

    struct Stats {
        uint64_t requests = 0;
        uint64_t bytesUp = 0;
        uint64_t bytesDown = 0;
        uint32_t activeClients = 0;
    };
    Stats stats() const;

private:
    friend struct ProxyServerTest;

    struct Client {
        SOCKET sock = INVALID_SOCKET;
        std::atomic<bool> cancelled{false};
        std::atomic<bool> done{false};
        std::mutex mu;
        std::shared_ptr<IByteStream> stream;
        std::shared_ptr<ConnectionActivity> activity;
        std::thread thread;
    };

    void acceptLoop();
    void clientThread(Client* client);
    void handleClient(Client* client);
    void relay(SOCKET local, const std::shared_ptr<IByteStream>& remote, Client* client, uint16_t port,
               const uint8_t* initial, size_t initialSize, std::wstring& failure);
    void log(const std::wstring& message) const;

    std::shared_ptr<ITunnelConnector> connector_;
    uint16_t requestedPort_;
    uint16_t port_ = 0;
    std::string bindAddress_;
    LogCallback log_;
    std::atomic<bool> running_{false};
    SOCKET listenSocket_ = INVALID_SOCKET;
    std::thread acceptThread_;
    std::vector<std::unique_ptr<Client>> clients_;
    bool wsaStarted_ = false;
    std::atomic<uint64_t> requests_{0};
    std::atomic<uint64_t> bytesUp_{0};
    std::atomic<uint64_t> bytesDown_{0};
    std::atomic<uint32_t> activeClients_{0};
};

}  // namespace pw
