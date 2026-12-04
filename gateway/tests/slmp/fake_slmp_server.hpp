#pragma once

// Deterministic in-process SLMP 3E binary TCP server ("fake PLC") for SlmpTcpClient tests.
//
// Plain POSIX TCP on 127.0.0.1 with an ephemeral port; one thread accepts one connection at a
// time and answers requests strictly in arrival order. Requests are framed by the 3E header's
// data length (reassembled across segments). Each request is passed to a scripted handler that
// returns actions: bytes to send (each optionally delayed, so a response can be split into
// fragments) and whether to close the connection afterwards. Independent of the client's codec:
// responses are assembled byte by byte here.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ieg::slmp::testing {

using Bytes = std::vector<std::uint8_t>;

struct ServerAction
{
    Bytes bytes;                        // written with one send() call (may be empty)
    std::chrono::milliseconds delay{0}; // slept before sending
    bool close_after{false};            // close the connection after this action
};

using ServerHandler = std::function<std::vector<ServerAction>(const Bytes& request)>;

inline void put_le16(Bytes& bytes, std::uint16_t value)
{
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
}

// A 3E binary response to `request`: subheader D0 00, the request's routing (bytes 2..6) echoed,
// data length = 2 + data.size(), `end_code`, then `data`.
inline Bytes make_response(const Bytes& request, std::uint16_t end_code, const Bytes& data)
{
    if (request.size() < 9) {
        throw std::invalid_argument("make_response: request too short");
    }
    Bytes bytes{0xD0, 0x00, request[2], request[3], request[4], request[5], request[6]};
    put_le16(bytes, static_cast<std::uint16_t>(2 + data.size()));
    put_le16(bytes, end_code);
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

// A failure response with the 9 bytes of error information: the request's routing (bytes 2..6),
// command (11, 12) and subcommand (13, 14).
inline Bytes make_error_response(const Bytes& request, std::uint16_t end_code)
{
    if (request.size() < 15) {
        throw std::invalid_argument("make_error_response: request too short");
    }
    const Bytes info{request[2],  request[3],  request[4],  request[5], request[6],
                     request[11], request[12], request[13], request[14]};
    return make_response(request, end_code, info);
}

// Little-endian bytes of `words`.
inline Bytes word_bytes(const std::vector<std::uint16_t>& words)
{
    Bytes bytes;
    for (const auto word : words) {
        put_le16(bytes, word);
    }
    return bytes;
}

// Head device number (24-bit LE at 15..17) and point count (LE at 19..20) of a D read request.
inline std::uint32_t request_head_device(const Bytes& request)
{
    return static_cast<std::uint32_t>(request.at(15)) |
           (static_cast<std::uint32_t>(request.at(16)) << 8U) |
           (static_cast<std::uint32_t>(request.at(17)) << 16U);
}

inline std::uint16_t request_point_count(const Bytes& request)
{
    return static_cast<std::uint16_t>(request.at(19) | (request.at(20) << 8U));
}

// `bytes` as separate actions of at most `chunk` bytes each, every one after `delay`.
inline std::vector<ServerAction> fragmented(const Bytes& bytes, std::size_t chunk,
                                            std::chrono::milliseconds delay)
{
    std::vector<ServerAction> actions;
    for (std::size_t offset = 0; offset < bytes.size(); offset += chunk) {
        const auto end = std::min(bytes.size(), offset + chunk);
        actions.push_back(ServerAction{.bytes = Bytes(bytes.begin() + static_cast<long>(offset),
                                                      bytes.begin() + static_cast<long>(end)),
                                       .delay = delay,
                                       .close_after = false});
    }
    return actions;
}

inline const sockaddr* as_sockaddr(const sockaddr_in& address) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX sockaddr API.
    return reinterpret_cast<const sockaddr*>(&address);
}

inline sockaddr* as_sockaddr(sockaddr_in& address) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX sockaddr API.
    return reinterpret_cast<sockaddr*>(&address);
}

// A TCP socket bound to 127.0.0.1:`port` (0 = ephemeral), listening with `backlog`.
inline int open_loopback_listener(int backlog, std::uint16_t port = 0)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        throw std::runtime_error("socket() failed");
    }
    const int enable = 1;
    static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::bind(fd, as_sockaddr(address), sizeof(address)) != 0 || ::listen(fd, backlog) != 0) {
        ::close(fd);
        throw std::runtime_error("bind/listen(127.0.0.1) failed");
    }
    return fd;
}

inline std::uint16_t local_port_of(int fd)
{
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getsockname(fd, as_sockaddr(address), &length) != 0) {
        throw std::runtime_error("getsockname() failed");
    }
    return ntohs(address.sin_port);
}

// A loopback port on which nothing listens (bound once, then released).
inline std::uint16_t unused_loopback_port()
{
    const int fd = open_loopback_listener(1);
    const auto port = local_port_of(fd);
    ::close(fd);
    return port;
}

class FakeSlmpServer
{
public:
    explicit FakeSlmpServer(ServerHandler handler)
        : handler_(std::move(handler)), listen_fd_(open_loopback_listener(4)),
          port_(local_port_of(listen_fd_))
    {
        thread_ = std::thread([this] { run(); });
    }

    ~FakeSlmpServer()
    {
        stop_ = true;
        thread_.join();
        close_connection();
        ::close(listen_fd_);
    }

    FakeSlmpServer(const FakeSlmpServer&) = delete;
    FakeSlmpServer& operator=(const FakeSlmpServer&) = delete;
    FakeSlmpServer(FakeSlmpServer&&) = delete;
    FakeSlmpServer& operator=(FakeSlmpServer&&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    [[nodiscard]] std::vector<Bytes> requests() const
    {
        const std::lock_guard lock(mutex_);
        return requests_;
    }

    // Connections accepted so far.
    [[nodiscard]] std::size_t connections() const noexcept { return connections_.load(); }

    // Waits until `count` requests were received and fully handled (actions performed).
    bool wait_handled(std::size_t count, std::chrono::milliseconds timeout) const
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (handled_.load() >= count) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        return handled_.load() >= count;
    }

    // Waits until the server has seen the client close the current connection.
    bool wait_disconnected(std::chrono::milliseconds timeout) const
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (!connected_.load()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        return !connected_.load();
    }

private:
    void close_connection() noexcept
    {
        if (connection_fd_ >= 0) {
            ::close(connection_fd_);
            connection_fd_ = -1;
        }
        pending_.clear();
        connected_ = false;
    }

    void run()
    {
        Bytes buffer(65'536);
        while (!stop_) {
            const int fd = connection_fd_ >= 0 ? connection_fd_ : listen_fd_;
            pollfd descriptor{.fd = fd, .events = POLLIN, .revents = 0};
            if (::poll(&descriptor, 1, 10) <= 0) {
                continue;
            }
            if (connection_fd_ < 0) {
                connection_fd_ = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
                if (connection_fd_ >= 0) {
                    ++connections_;
                    connected_ = true;
                }
                continue;
            }
            const auto received = ::recv(connection_fd_, buffer.data(), buffer.size(), 0);
            if (received <= 0) {
                close_connection(); // client closed (or reset): wait for the next one
                continue;
            }
            pending_.insert(pending_.end(), buffer.begin(), buffer.begin() + received);
            handle_complete_requests();
        }
    }

    void handle_complete_requests()
    {
        while (connection_fd_ >= 0 && pending_.size() >= 9) {
            const std::size_t length = pending_[7] | (std::size_t{pending_[8]} << 8U);
            if (pending_.size() < 9 + length) {
                return;
            }
            const Bytes request(pending_.begin(), pending_.begin() + static_cast<long>(9 + length));
            pending_.erase(pending_.begin(), pending_.begin() + static_cast<long>(9 + length));
            {
                const std::lock_guard lock(mutex_);
                requests_.push_back(request);
            }
            for (const auto& action : handler_(request)) {
                if (action.delay.count() > 0) {
                    std::this_thread::sleep_for(action.delay);
                }
                if (!action.bytes.empty() && connection_fd_ >= 0) {
                    static_cast<void>(::send(connection_fd_, action.bytes.data(),
                                             action.bytes.size(), MSG_NOSIGNAL));
                }
                if (action.close_after) {
                    close_connection();
                }
            }
            ++handled_;
        }
    }

    ServerHandler handler_;
    int listen_fd_;
    std::uint16_t port_;
    int connection_fd_{-1}; // owned by the server thread (and the destructor after join)
    Bytes pending_;         // server thread only
    std::atomic<bool> stop_{false};
    std::atomic<bool> connected_{false};
    std::atomic<std::size_t> connections_{0};
    std::atomic<std::size_t> handled_{0};
    mutable std::mutex mutex_;
    std::vector<Bytes> requests_;
    std::thread thread_;
};

} // namespace ieg::slmp::testing
