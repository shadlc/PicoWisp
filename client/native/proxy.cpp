#include "proxy.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iphlpapi.h>
#include <optional>
#include <stdexcept>
#include <winnls.h>
#include <ws2tcpip.h>

namespace pw {

namespace {

// Apply backpressure before the browser can fill a large local TCP receive queue.
constexpr int kUploadReceive = 8192;
void limitUploadQueue(SOCKET socket) {
    setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&kUploadReceive), sizeof(kUploadReceive));
}

std::wstring processPathFor(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    std::wstring path(32768, L'\0');
    DWORD length = static_cast<DWORD>(path.size());
    bool ok = QueryFullProcessImageNameW(process, 0, path.data(), &length) != FALSE;
    CloseHandle(process);
    if (!ok) return {};
    path.resize(length);
    return path;
}

// Resolve the owner while the accepted socket is live; the PID table otherwise only has the server end.
void identifyClient(SOCKET socket, ConnectionActivity& activity, bool attributeToSelf) {
    sockaddr_in peer{}, local{};
    int peerLength = sizeof(peer), localLength = sizeof(local);
    if (getpeername(socket, reinterpret_cast<sockaddr*>(&peer), &peerLength) != 0 ||
        peer.sin_family != AF_INET || getsockname(socket, reinterpret_cast<sockaddr*>(&local), &localLength) != 0 ||
        local.sin_family != AF_INET) {
        return;
    }
    char address[INET_ADDRSTRLEN]{};
    if (InetNtopA(AF_INET, &peer.sin_addr, address, sizeof(address)) != nullptr) {
        activity.localAddress = utf8ToWide(address) + L":" + std::to_wstring(ntohs(peer.sin_port));
    }
    if (attributeToSelf) {
        wchar_t path[32768]{};
        DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        activity.processPath.assign(path, length);
        size_t slash = activity.processPath.find_last_of(L"\\/");
        activity.processName = slash == std::wstring::npos ? activity.processPath : activity.processPath.substr(slash + 1);
        return;
    }
    DWORD size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != ERROR_INSUFFICIENT_BUFFER ||
        size == 0) {
        return;
    }
    std::vector<BYTE> storage(size);
    auto* table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(storage.data());
    if (GetExtendedTcpTable(table, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR) return;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_ESTAB || row.dwLocalAddr != peer.sin_addr.s_addr ||
            static_cast<uint16_t>(row.dwLocalPort) != peer.sin_port || row.dwRemoteAddr != local.sin_addr.s_addr ||
            static_cast<uint16_t>(row.dwRemotePort) != local.sin_port) {
            continue;
        }
        activity.processPath = processPathFor(row.dwOwningPid);
        size_t slash = activity.processPath.find_last_of(L"\\/");
        activity.processName = slash == std::wstring::npos ? activity.processPath : activity.processPath.substr(slash + 1);
        return;
    }
}

constexpr size_t kMaxHeaderBytes = 65536;
constexpr size_t kHeadBufferBytes = kMaxHeaderBytes + 4096;
constexpr DWORD kLocalIoTimeoutMs = 250;
constexpr auto kHeaderDeadline = std::chrono::seconds(30);

struct ProxyError {
    int code = 0;
    const char* reason = "";
    std::string detail;
};

struct HeaderLine {
    std::string raw;
    std::string name;
};

struct ParsedRequest {
    std::string method;
    std::string target;
    std::string version;
    std::vector<HeaderLine> headers;
};

struct RequestHead {
    std::string headerText;
    std::vector<uint8_t> leftover;
};

struct HttpTarget {
    std::string host;
    uint16_t port = 80;
    std::string originForm;
};

bool asciiIEquals(const std::string& a, const char* b) {
    size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char x = static_cast<unsigned char>(a[i]);
        unsigned char y = static_cast<unsigned char>(b[i]);
        if (x >= 'A' && x <= 'Z') x = static_cast<unsigned char>(x + 32);
        if (y >= 'A' && y <= 'Z') y = static_cast<unsigned char>(y + 32);
        if (x != y) return false;
    }
    return true;
}

bool startsWithIgnoreCase(const std::string& value, const char* prefix) {
    size_t n = std::strlen(prefix);
    if (value.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char x = static_cast<unsigned char>(value[i]);
        unsigned char y = static_cast<unsigned char>(prefix[i]);
        if (x >= 'A' && x <= 'Z') x = static_cast<unsigned char>(x + 32);
        if (y >= 'A' && y <= 'Z') y = static_cast<unsigned char>(y + 32);
        if (x != y) return false;
    }
    return true;
}

bool isHopByHopHeader(const std::string& name) {
    return asciiIEquals(name, "Connection") || asciiIEquals(name, "Proxy-Connection") ||
           asciiIEquals(name, "Proxy-Authorization") || asciiIEquals(name, "Keep-Alive") ||
           asciiIEquals(name, "Upgrade") || asciiIEquals(name, "TE") ||
           asciiIEquals(name, "Trailer");
}

std::string toAsciiHost(const std::string& host) {
    if (host.empty()) throw ProxyError{400, "Bad Request", "Target host is empty."};
    bool ascii = true;
    for (unsigned char c : host) {
        if (c > 0x7F) {
            ascii = false;
            break;
        }
    }
    std::string result;
    if (ascii) {
        result = host;
    } else {
        int wideLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host.data(),
                                          static_cast<int>(host.size()), nullptr, 0);
        std::wstring wide;
        if (wideLen > 0) {
            wide.resize(static_cast<size_t>(wideLen));
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host.data(),
                                static_cast<int>(host.size()), wide.data(), wideLen);
        } else {
            wide.reserve(host.size());
            for (unsigned char c : host) wide.push_back(static_cast<wchar_t>(c));
        }
        using IdnToAsciiFn = int(WINAPI*)(DWORD, LPCWSTR, int, LPWSTR, int);
        static IdnToAsciiFn fn = [] {
            HMODULE module = LoadLibraryW(L"normaliz.dll");
            return module == nullptr ? nullptr
                                     : reinterpret_cast<IdnToAsciiFn>(
                                           GetProcAddress(module, "IdnToAscii"));
        }();
        if (fn == nullptr) throw ProxyError{400, "Bad Request", "Invalid target host."};
        int asciiLen = fn(0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0);
        if (asciiLen <= 0) throw ProxyError{400, "Bad Request", "Invalid target host."};
        std::wstring asciiWide(static_cast<size_t>(asciiLen), L'\0');
        if (fn(0, wide.c_str(), static_cast<int>(wide.size()), asciiWide.data(), asciiLen) <= 0) {
            throw ProxyError{400, "Bad Request", "Invalid target host."};
        }
        result = wideToUtf8(asciiWide);
    }
    if (result.empty() || result.size() > 255) {
        throw ProxyError{400, "Bad Request", "Invalid target host."};
    }
    for (unsigned char c : result) {
        if (c <= 0x20 || c > 0x7E) {
            throw ProxyError{400, "Bad Request", "Invalid target host."};
        }
    }
    return result;
}

uint16_t parsePortStrict(const std::string& text, bool connectRequest) {
    if (text.empty() || text.size() > 5) {
        throw ProxyError{400, "Bad Request",
                         connectRequest ? "Invalid CONNECT port." : "Invalid target port."};
    }
    uint32_t value = 0;
    for (unsigned char c : text) {
        if (c < '0' || c > '9') {
            throw ProxyError{400, "Bad Request",
                             connectRequest ? "Invalid CONNECT port." : "Invalid target port."};
        }
        value = value * 10 + static_cast<uint32_t>(c - '0');
    }
    if (value < 1 || value > 65535) {
        throw ProxyError{400, "Bad Request",
                         connectRequest ? "Invalid CONNECT port." : "Invalid target port."};
    }
    return static_cast<uint16_t>(value);
}

std::pair<std::string, uint16_t> parseConnectTarget(const std::string& target) {
    if (!target.empty() && target.front() == '[') {
        throw ProxyError{502, "Bad Gateway", "IPv6 targets are not supported."};
    }
    size_t colon = target.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon == target.size() - 1 ||
        target.find(':') != colon) {
        throw ProxyError{400, "Bad Request", "CONNECT requires host:port."};
    }
    uint16_t port = parsePortStrict(target.substr(colon + 1), true);
    return {toAsciiHost(target.substr(0, colon)), port};
}

HttpTarget parseHttpTarget(const std::string& target) {
    if (target.find('#') != std::string::npos) {
        throw ProxyError{400, "Bad Request", "Invalid request target."};
    }
    if (!startsWithIgnoreCase(target, "http://")) {
        throw ProxyError{400, "Bad Request",
                         "Only absolute http:// URLs and CONNECT are supported."};
    }
    std::string rest = target.substr(7);
    size_t delimiter = rest.find_first_of("/?");
    std::string authority = rest.substr(0, delimiter);
    std::string tail = delimiter == std::string::npos ? std::string() : rest.substr(delimiter);
    if (authority.empty()) {
        throw ProxyError{400, "Bad Request",
                         "Only absolute http:// URLs and CONNECT are supported."};
    }
    size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty()) {
        throw ProxyError{400, "Bad Request",
                         "Only absolute http:// URLs and CONNECT are supported."};
    }
    if (authority.front() == '[') {
        throw ProxyError{502, "Bad Gateway", "IPv6 targets are not supported."};
    }
    size_t firstColon = authority.find(':');
    if (firstColon != std::string::npos && authority.find(':', firstColon + 1) != std::string::npos) {
        throw ProxyError{502, "Bad Gateway", "IPv6 targets are not supported."};
    }
    std::string hostPart = authority;
    uint16_t port = 80;
    if (firstColon != std::string::npos) {
        hostPart = authority.substr(0, firstColon);
        port = parsePortStrict(authority.substr(firstColon + 1), false);
    }
    HttpTarget result;
    result.host = toAsciiHost(hostPart);
    result.port = port;
    if (tail.empty()) {
        result.originForm = "/";
    } else if (tail.front() == '?') {
        result.originForm = "/" + tail;
    } else {
        result.originForm = tail;
    }
    return result;
}

ParsedRequest parseRequest(const std::string& text) {
    size_t lineEnd = text.find("\r\n");
    std::string requestLine = text.substr(0, lineEnd);
    if (text.empty()) throw ProxyError{400, "Bad Request", "Empty request."};
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < requestLine.size()) {
        while (pos < requestLine.size() && requestLine[pos] == ' ') ++pos;
        if (pos >= requestLine.size()) break;
        size_t end = requestLine.find(' ', pos);
        if (end == std::string::npos) end = requestLine.size();
        parts.push_back(requestLine.substr(pos, end - pos));
        pos = end;
    }
    if (parts.size() != 3 || parts[2].rfind("HTTP/", 0) != 0) {
        throw ProxyError{400, "Bad Request", "Malformed request line."};
    }
    ParsedRequest request;
    request.method = parts[0];
    request.target = parts[1];
    request.version = parts[2];
    size_t cursor = lineEnd == std::string::npos ? text.size() : lineEnd + 2;
    while (cursor < text.size()) {
        size_t end = text.find("\r\n", cursor);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(cursor, end - cursor);
        cursor = end == text.size() ? text.size() : end + 2;
        if (line.empty()) continue;
        if (line[0] == ' ' || line[0] == '\t') {
            throw ProxyError{400, "Bad Request", "Folded headers are not supported."};
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            throw ProxyError{400, "Bad Request", "Malformed request header."};
        }
        size_t begin = 0;
        size_t finish = colon;
        while (begin < finish && (line[begin] == ' ' || line[begin] == '\t')) ++begin;
        while (finish > begin && (line[finish - 1] == ' ' || line[finish - 1] == '\t')) --finish;
        if (begin == finish) {
            throw ProxyError{400, "Bad Request", "Malformed request header."};
        }
        request.headers.push_back(HeaderLine{line, line.substr(begin, finish - begin)});
    }
    return request;
}

bool sendAllRaw(SOCKET sock, const void* data, size_t length,
                const std::atomic<bool>* cancelled = nullptr) {
    const char* cursor = static_cast<const char*>(data);
    while (length > 0) {
        if (cancelled != nullptr && cancelled->load()) return false;
        int chunk = static_cast<int>(std::min<size_t>(length, 1u << 20));
        int sent = send(sock, cursor, chunk, 0);
        if (sent <= 0) {
            int code = WSAGetLastError();
            if (cancelled != nullptr && !cancelled->load() &&
                (code == WSAETIMEDOUT || code == WSAEWOULDBLOCK)) {
                continue;
            }
            return false;
        }
        cursor += sent;
        length -= static_cast<size_t>(sent);
    }
    return true;
}

std::wstring socketErrorText(int code) {
    return winErrorText(static_cast<DWORD>(code));
}

void tryWriteError(SOCKET local, int code, const char* reason, const std::string& detail) {
    std::string body = "PicoWisp: " + detail + "\r\n";
    std::string head = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n" +
                       "Content-Type: text/plain; charset=utf-8\r\n" +
                       "Content-Length: " + std::to_string(body.size()) + "\r\n" +
                       "Connection: close\r\nProxy-Agent: PicoWisp\r\n\r\n";
    if (!sendAllRaw(local, head.data(), head.size())) return;
    sendAllRaw(local, body.data(), body.size());
}

struct ConnectFailure {
    int code;
    const char* reason;
    const char* detail;
};

ConnectFailure describeFailure(CloseReason reason) {
    if (reason == CloseReason::NoWifi) {
        return {503, "Service Unavailable", "Pico Wi-Fi is not connected."};
    }
    if (reason == CloseReason::Timeout) {
        return {504, "Gateway Timeout", "Connection to the target timed out."};
    }
    return {502, "Bad Gateway", "Connection to the target failed."};
}

std::optional<RequestHead> readRequestHead(SOCKET local, const std::atomic<bool>* cancelled) {
    auto deadline = std::chrono::steady_clock::now() + kHeaderDeadline;
    std::vector<uint8_t> buffer(kHeadBufferBytes);
    size_t total = 0;
    size_t scanFrom = 0;
    for (;;) {
        if (cancelled->load()) return std::nullopt;
        size_t searchStart = scanFrom > 3 ? scanFrom - 3 : 0;
        for (size_t i = searchStart; i + 3 < total; ++i) {
            if (buffer[i] == '\r' && buffer[i + 1] == '\n' && buffer[i + 2] == '\r' &&
                buffer[i + 3] == '\n') {
                if (i > kMaxHeaderBytes) {
                    throw ProxyError{431, "Request Header Fields Too Large",
                                     "Request headers are too large."};
                }
                RequestHead head;
                head.headerText.assign(reinterpret_cast<const char*>(buffer.data()), i);
                head.leftover.assign(buffer.begin() + static_cast<ptrdiff_t>(i + 4),
                                     buffer.begin() + static_cast<ptrdiff_t>(total));
                return head;
            }
        }
        scanFrom = total;
        if (total == buffer.size()) {
            throw ProxyError{431, "Request Header Fields Too Large", "Request headers are too large."};
        }
        int count = recv(local, reinterpret_cast<char*>(buffer.data() + total),
                         static_cast<int>(buffer.size() - total), 0);
        if (count == 0) {
            if (total == 0) return std::nullopt;
            throw ProxyError{400, "Bad Request", "Incomplete request headers."};
        }
        if (count < 0) {
            int code = WSAGetLastError();
            if (code == WSAETIMEDOUT || code == WSAEWOULDBLOCK) {
                if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
                continue;
            }
            return std::nullopt;
        }
        total += static_cast<size_t>(count);
    }
}

}  // namespace

ProxyServer::ProxyServer(std::shared_ptr<ITunnelConnector> connector, uint16_t port,
                         LogCallback log, std::string bindAddress)
    : connector_(std::move(connector)),
      requestedPort_(port),
      bindAddress_(std::move(bindAddress)),
      log_(std::move(log)) {}

ProxyServer::~ProxyServer() {
    try {
        stop();
    } catch (...) {
    }
}

void ProxyServer::log(const std::wstring& message) const {
    if (log_) log_(message);
}

ProxyServer::Stats ProxyServer::stats() const {
    return Stats{requests_.load(), bytesUp_.load(), bytesDown_.load(), activeClients_.load()};
}

void ProxyServer::start() {
    if (running_.load()) throw std::runtime_error("Proxy is already running.");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(requestedPort_);
    if (InetPtonA(AF_INET, bindAddress_.c_str(), &address.sin_addr) != 1) {
        throw std::runtime_error("Invalid IPv4 listen address.");
    }
    WSADATA wsa{};
    int wsaResult = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaResult != 0) {
        throw std::runtime_error(wideToUtf8(L"Winsock initialization failed: " +
                                            winErrorText(static_cast<DWORD>(wsaResult))));
    }
    wsaStarted_ = true;
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        std::wstring message = L"Could not create the proxy listener: " + socketErrorText(WSAGetLastError());
        WSACleanup();
        wsaStarted_ = false;
        throw std::runtime_error(wideToUtf8(message));
    }
    BOOL exclusive = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
               sizeof(exclusive));
    limitUploadQueue(listener);
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
        int errorCode = WSAGetLastError();
        closesocket(listener);
        WSACleanup();
        wsaStarted_ = false;
        std::wstring message = L"Cannot listen on " + utf8ToWide(bindAddress_) + L":" +
                               std::to_wstring(requestedPort_) + L": " + socketErrorText(errorCode);
        throw std::runtime_error(wideToUtf8(message));
    }
    if (listen(listener, 128) == SOCKET_ERROR) {
        int errorCode = WSAGetLastError();
        closesocket(listener);
        WSACleanup();
        wsaStarted_ = false;
        throw std::runtime_error(wideToUtf8(L"Proxy listen failed: " + socketErrorText(errorCode)));
    }
    int length = sizeof(address);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
        port_ = ntohs(address.sin_port);
    } else {
        port_ = requestedPort_;
    }
    listenSocket_ = listener;
    requests_.store(0);
    bytesUp_.store(0);
    bytesDown_.store(0);
    activeClients_.store(0);
    running_.store(true);
    acceptThread_ = std::thread(&ProxyServer::acceptLoop, this);
    log(bindAddress_ == "0.0.0.0" ? L"HTTP proxy started on all interfaces." : L"HTTP proxy started.");
}

void ProxyServer::acceptLoop() {
    while (running_.load()) {
        for (auto it = clients_.begin(); it != clients_.end();) {
            if ((*it)->done.load()) {
                if ((*it)->thread.joinable()) (*it)->thread.join();
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listenSocket_, &readSet);
        timeval timeout{};
        timeout.tv_sec = 0;
        timeout.tv_usec = 200000;
        int ready = select(0, &readSet, nullptr, nullptr, &timeout);
        if (ready <= 0) continue;
        if (!FD_ISSET(listenSocket_, &readSet)) continue;
        sockaddr_in peer{};
        int peerLength = sizeof(peer);
        SOCKET accepted = accept(listenSocket_, reinterpret_cast<sockaddr*>(&peer), &peerLength);
        if (accepted == INVALID_SOCKET) {
            if (running_.load()) {
                log(L"Proxy accept failed: " + socketErrorText(WSAGetLastError()));
            }
            break;
        }
        if (clients_.size() >= clientLimit) { closesocket(accepted); continue; }
        auto client = std::make_unique<Client>();
        client->sock = accepted;
        client->activity = std::make_shared<ConnectionActivity>();
        client->activity->startedAt = std::chrono::system_clock::now();
        Client* raw = client.get();
        clients_.push_back(std::move(client));
        raw->thread = std::thread(&ProxyServer::clientThread, this, raw);
    }
}

void ProxyServer::clientThread(Client* client) {
    activeClients_.fetch_add(1);
    try {
        identifyClient(client->sock, *client->activity, attributeToSelf);
        handleClient(client);
    } catch (const std::exception& ex) {
        if (!client->cancelled.load()) {
            log(L"Client connection ended: " + utf8ToWide(ex.what()));
        }
    } catch (...) {
        if (!client->cancelled.load()) log(L"Client connection ended");
    }
    SOCKET socketToClose = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(client->mu);
        client->stream.reset();
        socketToClose = client->sock;
        client->sock = INVALID_SOCKET;
    }
    if (socketToClose != INVALID_SOCKET) closesocket(socketToClose);
    client->done.store(true);
    activeClients_.fetch_sub(1);
}

void ProxyServer::handleClient(Client* client) {
    SOCKET local = client->sock;
    limitUploadQueue(local);
    BOOL noDelay = TRUE;
    setsockopt(local, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay),
               sizeof(noDelay));
    DWORD ioTimeout = kLocalIoTimeoutMs;
    setsockopt(local, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ioTimeout),
               sizeof(ioTimeout));
    setsockopt(local, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ioTimeout),
               sizeof(ioTimeout));
    if (client->cancelled.load()) return;
    std::optional<RequestHead> head;
    try {
        head = readRequestHead(local, &client->cancelled);
    } catch (const ProxyError& error) {
        if (!client->cancelled.load()) tryWriteError(local, error.code, error.reason, error.detail);
        return;
    }
    if (!head || client->cancelled.load()) return;

    ParsedRequest request;
    try {
        request = parseRequest(head->headerText);
    } catch (const ProxyError& error) {
        tryWriteError(local, error.code, error.reason, error.detail);
        return;
    }
    requests_.fetch_add(1);

    if (asciiIEquals(request.method, "CONNECT")) {
        client->activity->protocol = TunnelProtocol::Tcp;
        std::string host;
        uint16_t port = 0;
        try {
            auto target = parseConnectTarget(request.target);
            host = target.first;
            port = target.second;
        } catch (const ProxyError& error) {
            tryWriteError(local, error.code, error.reason, error.detail);
            return;
        }
        CloseReason reason = CloseReason::Aborted;
        std::shared_ptr<IByteStream> remote =
            connector_->connect(host, port, &reason, &client->cancelled);
        if (!remote) {
            if (client->cancelled.load()) return;
            ConnectFailure failure = describeFailure(reason);
            log(L"CONNECT " + utf8ToWide(host) + L":" + std::to_wstring(port) + L" failed: " +
                utf8ToWide(failure.detail));
            tryWriteError(local, failure.code, failure.reason, failure.detail);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(client->mu);
            if (client->cancelled.load()) {
                remote->cancel();
                remote->close();
                return;
            }
            client->stream = remote;
        }
        connector_->attachActivity(remote.get(), client->activity);
        const char established[] =
            "HTTP/1.1 200 Connection Established\r\nProxy-Agent: PicoWisp\r\n\r\n";
        if (!sendAllRaw(local, established, sizeof(established) - 1)) {
            remote->close();
            return;
        }
        if (!head->leftover.empty()) {
            CloseReason writeReason = CloseReason::Aborted;
            if (!remote->write(head->leftover.data(), head->leftover.size(), &writeReason)) {
                if (!client->cancelled.load()) {
                    log(L"Tunnel closed " + utf8ToWide(host) + L":" + std::to_wstring(port) + L": " +
                        closeReasonError(writeReason));
                }
                remote->close();
                return;
            }
            bytesUp_.fetch_add(static_cast<uint64_t>(head->leftover.size()));
            client->activity->bytesUp.fetch_add(static_cast<uint64_t>(head->leftover.size()),
                                                std::memory_order_relaxed);
            ProtocolSniffer earlyUpload(port, false);
            earlyUpload.feed(head->leftover.data(), head->leftover.size(), *client->activity);
        }
        log(L"CONNECT " + utf8ToWide(host) + L":" + std::to_wstring(port));
        std::wstring failure;
        relay(local, remote, client, port, failure);
        if (!failure.empty() && !client->cancelled.load()) {
            log(L"Tunnel closed " + utf8ToWide(host) + L":" + std::to_wstring(port) + L": " + failure);
        }
        remote->close();
        return;
    }

    HttpTarget target;
    try {
        target = parseHttpTarget(request.target);
    } catch (const ProxyError& error) {
        tryWriteError(local, error.code, error.reason, error.detail);
        return;
    }
    client->activity->protocol = TunnelProtocol::Http;
    CloseReason reason = CloseReason::Aborted;
    std::shared_ptr<IByteStream> remote =
        connector_->connect(target.host, target.port, &reason, &client->cancelled);
    if (!remote) {
        if (client->cancelled.load()) return;
        ConnectFailure failure = describeFailure(reason);
        log(utf8ToWide(request.method) + L" http://" + utf8ToWide(target.host) + L":" +
            std::to_wstring(target.port) + L" failed: " + utf8ToWide(failure.detail));
        tryWriteError(local, failure.code, failure.reason, failure.detail);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(client->mu);
        if (client->cancelled.load()) {
            remote->cancel();
            remote->close();
            return;
        }
        client->stream = remote;
    }
    connector_->attachActivity(remote.get(), client->activity);
    std::string outgoing = request.method + " " + target.originForm + " " + request.version + "\r\n";
    for (const HeaderLine& header : request.headers) {
        if (!isHopByHopHeader(header.name)) outgoing += header.raw + "\r\n";
    }
    outgoing += "Connection: close\r\n\r\n";
    outgoing.append(reinterpret_cast<const char*>(head->leftover.data()), head->leftover.size());
    CloseReason writeReason = CloseReason::Aborted;
    if (!remote->write(reinterpret_cast<const uint8_t*>(outgoing.data()), outgoing.size(),
                       &writeReason)) {
        if (!client->cancelled.load()) {
            log(L"HTTP forward closed " + utf8ToWide(target.host) + L":" +
                std::to_wstring(target.port) + L": " + closeReasonError(writeReason));
        }
        remote->close();
        return;
    }
    bytesUp_.fetch_add(static_cast<uint64_t>(outgoing.size()));
    client->activity->bytesUp.fetch_add(static_cast<uint64_t>(outgoing.size()), std::memory_order_relaxed);
    log(utf8ToWide(request.method) + L" http://" + utf8ToWide(target.host) + L":" +
        std::to_wstring(target.port));
    std::wstring failure;
    relay(local, remote, client, 0, failure);
    if (!failure.empty() && !client->cancelled.load()) {
        log(L"HTTP forward closed " + utf8ToWide(target.host) + L":" + std::to_wstring(target.port) +
            L": " + failure);
    }
    remote->close();
}

void ProxyServer::relay(SOCKET local, const std::shared_ptr<IByteStream>& remote, Client* client, uint16_t port,
                        std::wstring& failure) {
    failure.clear();
    const bool inspect = port != 0;
    ProtocolSniffer upload(port, false), download(port, true);
    std::atomic<ULONGLONG> lastIo{GetTickCount64()};
    std::atomic<bool> abortPump{false};
    std::atomic<bool> writing{false};
    std::mutex mu;
    std::condition_variable cv;
    bool firstDone = false;
    std::wstring firstError;
    auto finish = [&](std::wstring error) {
        std::lock_guard<std::mutex> lock(mu);
        if (!firstDone) {
            firstDone = true;
            firstError = std::move(error);
        }
        cv.notify_all();
    };

    std::thread toRemote([&] {
        // Four full frames fit two shared upload bursts without a 4-byte tail.
        std::vector<uint8_t> buffer(4 * kMaxTcpData);
        int capacity = 0, size = sizeof(capacity);
        getsockopt(local, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&capacity), &size);
        std::wstring error;
        for (;;) {
            if (abortPump.load() || client->cancelled.load()) break;
            int count = recv(local, reinterpret_cast<char*>(buffer.data()),
                             static_cast<int>(buffer.size()), 0);
            if (count > 0) {
                CloseReason reason = CloseReason::Aborted;
                writing = true;
                bool ok = remote->write(buffer.data(), static_cast<size_t>(count), &reason);
                writing = false;
                if (!ok) {
                    if (!client->cancelled.load()) error = closeReasonError(reason);
                    break;
                }
                if (idleSeconds) lastIo = GetTickCount64();
                bytesUp_.fetch_add(static_cast<uint64_t>(count));
                client->activity->bytesUp.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
                if (inspect) upload.feed(buffer.data(), static_cast<size_t>(count), *client->activity);
                u_long pending = 0;
                if (onUploadQueue && ioctlsocket(local, FIONREAD, &pending) == 0)
                    onUploadQueue(capacity, pending);
            } else if (count == 0) {
                break;
            } else {
                int code = WSAGetLastError();
                if (code == WSAETIMEDOUT || code == WSAEWOULDBLOCK) {
                    if (abortPump.load() || client->cancelled.load()) break;
                    continue;
                }
                if (!client->cancelled.load() && code != WSAECONNRESET &&
                    code != WSAECONNABORTED && code != WSAESHUTDOWN && code != WSAENOTCONN) {
                    error = L"Local read failed: " + socketErrorText(code);
                }
                break;
            }
        }
        finish(std::move(error));
    });

    std::thread toLocal([&] {
        std::vector<uint8_t> buffer(16384);
        std::wstring error;
        for (;;) {
            CloseReason reason = CloseReason::Aborted;
            int count = remote->read(buffer.data(), static_cast<int>(buffer.size()), &reason);
            if (count > 0) {
                if (!sendAllRaw(local, buffer.data(), static_cast<size_t>(count), &abortPump)) {
                    if (!client->cancelled.load() && !abortPump.load()) {
                        error = L"Local write failed.";
                    }
                    break;
                }
                if (idleSeconds) lastIo = GetTickCount64();
                bytesDown_.fetch_add(static_cast<uint64_t>(count));
                client->activity->bytesDown.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
                if (inspect) download.feed(buffer.data(), static_cast<size_t>(count), *client->activity);
            } else if (count == 0) {
                shutdown(local, SD_SEND);
                break;
            } else {
                if (!client->cancelled.load() && !abortPump.load()) error = closeReasonError(reason);
                break;
            }
        }
        finish(std::move(error));
    });

    {
        std::unique_lock<std::mutex> lock(mu);
        while (!firstDone) {
            ULONGLONG wait = 250;
            if (idleSeconds) {
                auto deadline = lastIo.load() + idleSeconds * 1000ULL;
                auto now = GetTickCount64();
                if (now >= deadline) { firstError = L"Idle timeout"; break; }
                wait = std::min(wait, deadline - now);
            }
            cv.wait_for(lock, std::chrono::milliseconds(wait));
            // A writer waiting for Pico credit cannot call recv to observe a reset.
            if (!firstDone && writing.load()) {
                WSAPOLLFD fd{local, POLLRDNORM, 0};
                if (WSAPoll(&fd, 1, 0) > 0 && (fd.revents & POLLERR)) firstDone = true;
            }
        }
    }
    abortPump.store(true);
    shutdown(local, SD_BOTH);
    remote->close();
    toRemote.join();
    toLocal.join();
    if (!client->cancelled.load()) failure = firstError;
}

void ProxyServer::stop() {
    if (!running_.exchange(false)) return;
    if (acceptThread_.joinable()) acceptThread_.join();
    if (listenSocket_ != INVALID_SOCKET) {
        closesocket(listenSocket_);
        listenSocket_ = INVALID_SOCKET;
    }
    for (auto& client : clients_) {
        std::lock_guard<std::mutex> lock(client->mu);
        client->cancelled.store(true);
        if (client->stream) client->stream->cancel();
        if (client->sock != INVALID_SOCKET) shutdown(client->sock, SD_BOTH);
    }
    for (auto& client : clients_) {
        if (client->thread.joinable()) client->thread.join();
        client->done.store(true);
    }
    clients_.clear();
    if (wsaStarted_) {
        WSACleanup();
        wsaStarted_ = false;
    }
    log(L"HTTP proxy stopped");
}

}  // namespace pw
