#pragma once

// Deterministic in-process FINS/UDP peer ("fake PLC") for FinsUdpClient tests.
//
// Plain POSIX UDP on 127.0.0.1 with an ephemeral port; one thread answers requests strictly in
// arrival order. Each request is passed to a scripted handler that returns the datagrams to send
// (each optionally delayed, optionally sent from a second socket to simulate a wrong sender).
// Independent of the client's own codec: responses are assembled byte by byte here.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace ieg::fins::testing {

using Bytes = std::vector<std::uint8_t>;

struct PeerReply
{
    Bytes bytes;
    std::chrono::milliseconds delay{0};
    bool from_other_socket{false};
};

using PeerHandler = std::function<std::vector<PeerReply>(const Bytes& request)>;

// A response to `request` (a FINS command) with swapped addresses, the request's SID and command,
// `end_code` and `data` appended.
inline Bytes make_response(const Bytes& request, std::uint16_t end_code, const Bytes& data)
{
    if (request.size() < 12) {
        throw std::invalid_argument("make_response: request too short");
    }
    Bytes bytes{0xC0,
                0x00,
                0x02,
                request[6],
                request[7],
                request[8],
                request[3],
                request[4],
                request[5],
                request[9],
                request[10],
                request[11],
                static_cast<std::uint8_t>(end_code >> 8U),
                static_cast<std::uint8_t>(end_code & 0xFFU)};
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

// Big-endian bytes of `words`.
inline Bytes word_bytes(const std::vector<std::uint16_t>& words)
{
    Bytes bytes;
    for (const auto word : words) {
        bytes.push_back(static_cast<std::uint8_t>(word >> 8U));
        bytes.push_back(static_cast<std::uint8_t>(word & 0xFFU));
    }
    return bytes;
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

inline int open_loopback_udp(std::uint16_t port = 0)
{
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        throw std::runtime_error("socket() failed");
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::bind(fd, as_sockaddr(address), sizeof(address)) != 0) {
        ::close(fd);
        throw std::runtime_error("bind(127.0.0.1) failed");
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

class FakeFinsPeer
{
public:
    explicit FakeFinsPeer(PeerHandler handler)
        : handler_(std::move(handler)), fd_(open_loopback_udp()), other_fd_(open_loopback_udp()),
          port_(local_port_of(fd_))
    {
        thread_ = std::thread([this] { run(); });
    }

    ~FakeFinsPeer()
    {
        stop_ = true;
        thread_.join();
        ::close(fd_);
        ::close(other_fd_);
    }

    FakeFinsPeer(const FakeFinsPeer&) = delete;
    FakeFinsPeer& operator=(const FakeFinsPeer&) = delete;
    FakeFinsPeer(FakeFinsPeer&&) = delete;
    FakeFinsPeer& operator=(FakeFinsPeer&&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    [[nodiscard]] std::vector<Bytes> requests() const
    {
        const std::lock_guard lock(mutex_);
        return requests_;
    }

    [[nodiscard]] std::vector<std::uint16_t> request_source_ports() const
    {
        const std::lock_guard lock(mutex_);
        return source_ports_;
    }

    // Waits until `count` requests were received and fully handled (replies sent).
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

private:
    void run()
    {
        Bytes buffer(65'536);
        while (!stop_) {
            pollfd descriptor{.fd = fd_, .events = POLLIN, .revents = 0};
            if (::poll(&descriptor, 1, 10) <= 0) {
                continue;
            }
            sockaddr_in client{};
            socklen_t length = sizeof(client);
            const auto received =
                ::recvfrom(fd_, buffer.data(), buffer.size(), 0, as_sockaddr(client), &length);
            if (received < 0) {
                continue;
            }
            const Bytes request(buffer.begin(), buffer.begin() + received);
            {
                const std::lock_guard lock(mutex_);
                requests_.push_back(request);
                source_ports_.push_back(ntohs(client.sin_port));
            }
            for (const auto& reply : handler_(request)) {
                if (reply.delay.count() > 0) {
                    std::this_thread::sleep_for(reply.delay);
                }
                const int from = reply.from_other_socket ? other_fd_ : fd_;
                static_cast<void>(::sendto(from, reply.bytes.data(), reply.bytes.size(), 0,
                                           as_sockaddr(client), length));
            }
            ++handled_;
        }
    }

    PeerHandler handler_;
    int fd_;
    int other_fd_;
    std::uint16_t port_;
    std::atomic<bool> stop_{false};
    std::atomic<std::size_t> handled_{0};
    mutable std::mutex mutex_;
    std::vector<Bytes> requests_;
    std::vector<std::uint16_t> source_ports_;
    std::thread thread_;
};

} // namespace ieg::fins::testing
