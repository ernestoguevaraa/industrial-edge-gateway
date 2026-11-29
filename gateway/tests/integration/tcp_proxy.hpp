#pragma once

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ieg::testing {

// Forwards TCP connections from its own loopback port to a loopback target port. set_down(true)
// simulates a network outage between a client and a server that both stay up: existing
// connections are closed and new ones are accepted and closed at once, until set_down(false).
// One thread, poll()-based; meant for low-volume test traffic such as MQTT.
class TcpProxy
{
public:
    explicit TcpProxy(std::uint16_t target_port)
        : target_port_(target_port), listener_(::socket(AF_INET, SOCK_STREAM, 0))
    {
        const int reuse = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address = loopback(0);
        socklen_t length = sizeof(address);
        // NOLINTNEXTLINE(*-reinterpret-cast): BSD sockets API.
        auto* generic = reinterpret_cast<sockaddr*>(&address);
        if (listener_ < 0 || ::bind(listener_, generic, sizeof(address)) != 0 ||
            ::getsockname(listener_, generic, &length) != 0 || ::listen(listener_, 16) != 0) {
            throw std::runtime_error("TcpProxy: cannot listen on a loopback port");
        }
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { run(); });
    }

    ~TcpProxy()
    {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        close_all();
        ::close(listener_);
    }

    TcpProxy(const TcpProxy&) = delete;
    TcpProxy& operator=(const TcpProxy&) = delete;
    TcpProxy(TcpProxy&&) = delete;
    TcpProxy& operator=(TcpProxy&&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    void set_down(bool down) noexcept { down_ = down; }

private:
    static sockaddr_in loopback(std::uint16_t port)
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        return address;
    }

    void run()
    {
        std::vector<char> buffer(std::size_t{16} * 1024);
        while (!stop_) {
            if (down_ && !pairs_.empty()) {
                close_all();
            }
            std::vector<pollfd> fds{{.fd = listener_, .events = POLLIN, .revents = 0}};
            for (const auto& [client, server] : pairs_) {
                fds.push_back({.fd = client, .events = POLLIN, .revents = 0});
                fds.push_back({.fd = server, .events = POLLIN, .revents = 0});
            }
            if (::poll(fds.data(), fds.size(), 20) <= 0) {
                continue;
            }
            // Only the pairs that were polled: accept_one() may append one that has no pollfd
            // entry yet (it is polled in the next round).
            const std::size_t polled = pairs_.size();
            if ((fds[0].revents & POLLIN) != 0) {
                accept_one();
            }
            std::vector<std::size_t> closed;
            for (std::size_t i = 0; i < polled; ++i) {
                const auto& [client, server] = pairs_[i];
                const bool client_ok = forward(fds[1 + 2 * i], client, server, buffer);
                const bool server_ok = forward(fds[2 + 2 * i], server, client, buffer);
                if (!client_ok || !server_ok) {
                    closed.push_back(i);
                }
            }
            for (const std::size_t index : std::views::reverse(closed)) {
                ::close(pairs_[index].first);
                ::close(pairs_[index].second);
                pairs_.erase(pairs_.begin() + static_cast<std::ptrdiff_t>(index));
            }
        }
    }

    void accept_one()
    {
        const int client = ::accept(listener_, nullptr, nullptr);
        if (client < 0) {
            return;
        }
        if (down_) {
            ::close(client); // outage: the connection is refused right after accept
            return;
        }
        const int server = ::socket(AF_INET, SOCK_STREAM, 0);
        const sockaddr_in target = loopback(target_port_);
        // NOLINTNEXTLINE(*-reinterpret-cast): BSD sockets API.
        const auto* generic = reinterpret_cast<const sockaddr*>(&target);
        if (server < 0 || ::connect(server, generic, sizeof(target)) != 0) {
            ::close(client);
            if (server >= 0) {
                ::close(server);
            }
            return;
        }
        pairs_.emplace_back(client, server);
    }

    // Copies what `from` has to `to`; false once `from` reached EOF or an error.
    static bool forward(const pollfd& polled, int from, int to, std::vector<char>& buffer)
    {
        if ((polled.revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
            return true;
        }
        const auto received = ::recv(from, buffer.data(), buffer.size(), 0);
        if (received <= 0) {
            return false;
        }
        std::size_t sent = 0;
        while (sent < static_cast<std::size_t>(received)) {
            const auto n = ::send(to, buffer.data() + sent,
                                  static_cast<std::size_t>(received) - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    void close_all()
    {
        for (const auto& [client, server] : pairs_) {
            ::close(client);
            ::close(server);
        }
        pairs_.clear();
    }

    std::uint16_t target_port_;
    int listener_{-1};
    std::uint16_t port_{0};
    std::atomic<bool> stop_{false};
    std::atomic<bool> down_{false};
    std::vector<std::pair<int, int>> pairs_; // (client, server); proxy thread only
    std::thread thread_;
};

} // namespace ieg::testing
