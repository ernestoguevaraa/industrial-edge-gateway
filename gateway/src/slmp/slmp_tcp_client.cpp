#include "ieg/slmp/slmp_tcp_client.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ieg::slmp {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kMaxTimeout = std::chrono::milliseconds{60'000};

std::string errno_text(int error)
{
    return std::string{std::strerror(error)}; // NOLINT(concurrency-mt-unsafe): diagnostics only
}

SlmpError make_error(SlmpErrorKind kind, std::string detail,
                     std::optional<int> system_errno = std::nullopt,
                     std::optional<std::uint16_t> end_code = std::nullopt)
{
    return SlmpError{.kind = kind,
                     .end_code = end_code,
                     .system_errno = system_errno,
                     .detail = std::move(detail)};
}

// POSIX allows EAGAIN and EWOULDBLOCK to differ; on Linux they are equal (and GCC's
// -Wlogical-op rejects comparing against both).
constexpr bool would_block(int error) noexcept
{
#if EAGAIN == EWOULDBLOCK
    return error == EAGAIN;
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

std::string hex_bytes(std::span<const std::uint8_t> bytes)
{
    std::string text;
    for (const auto byte : bytes) {
        if (!text.empty()) {
            text += ' ';
        }
        text += std::format("{:02X}", byte);
    }
    return text;
}

// POSIX socket calls take `sockaddr*`; sockaddr_in is the specified IPv4 variant of it.
const sockaddr* as_sockaddr(const sockaddr_in& address) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX sockaddr API.
    return reinterpret_cast<const sockaddr*>(&address);
}

enum class WaitOutcome : std::uint8_t
{
    Ready,
    Deadline,
    Failed,
};

// Waits until `fd` reports one of `events` (or an error/hang-up condition, which the following
// socket call reports precisely) or `deadline` passes; retries EINTR. Sets `error` on Failed.
WaitOutcome wait_for(int fd, short events, Clock::time_point deadline, int& error) noexcept
{
    while (true) {
        const auto remaining = deadline - Clock::now();
        if (remaining <= Clock::duration::zero()) {
            return WaitOutcome::Deadline;
        }
        pollfd descriptor{.fd = fd, .events = events, .revents = 0};
        const auto wait = std::chrono::ceil<std::chrono::milliseconds>(remaining);
        const int ready = ::poll(&descriptor, 1, static_cast<int>(wait.count()));
        if (ready > 0) {
            return WaitOutcome::Ready;
        }
        if (ready < 0 && errno != EINTR) {
            error = errno;
            return WaitOutcome::Failed;
        }
    }
}

std::string route_text(const SlmpRoute& route)
{
    return std::format(
        "network 0x{:02X}, station 0x{:02X}, module I/O 0x{:04X}, multidrop 0x{:02X}",
        route.network, route.station, route.module_io, route.multidrop);
}

} // namespace

void validate_options(const SlmpTcpClientOptions& options)
{
    std::string errors;
    if (options.host.empty()) {
        errors += "\n - host must not be empty";
    }
    if (options.port == 0) {
        errors += "\n - port must be 1..65535 (SLMP has no default port)";
    }
    if (options.monitoring_timer == 0) {
        errors += "\n - monitoring_timer must be 1..65535 (units of 250 ms; 0 = wait "
                  "indefinitely is not allowed)";
    }
    if (options.connect_timeout <= std::chrono::milliseconds::zero() ||
        options.connect_timeout > kMaxTimeout) {
        errors += "\n - connect_timeout must be 1..60000 ms";
    }
    if (options.timeout <= std::chrono::milliseconds::zero() || options.timeout > kMaxTimeout) {
        errors += "\n - timeout must be 1..60000 ms";
    }
    if (options.limits.max_words_per_read == 0 ||
        options.limits.max_words_per_read > kMaxWordsPerRead) {
        errors += std::format("\n - max_words_per_read must be 1..{}", kMaxWordsPerRead);
    }
    if (options.limits.d_area_words == 0 || options.limits.d_area_words > kMaxDAreaWords) {
        errors += std::format("\n - d_area_words must be 1..{}", kMaxDAreaWords);
    }
    if (!errors.empty()) {
        throw std::invalid_argument("invalid SlmpTcpClient options:" + errors);
    }
}

SlmpTcpClient::SlmpTcpClient(SlmpTcpClientOptions options)
    : options_(std::move(options)), receive_buffer_(kMaxResponseSize)
{
    validate_options(options_);
}

SlmpTcpClient::~SlmpTcpClient()
{
    close();
}

bool SlmpTcpClient::is_open() const noexcept
{
    return fd_ >= 0;
}

void SlmpTcpClient::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

SlmpError SlmpTcpClient::drop_connection(SlmpError error) noexcept
{
    if (is_open()) {
        close();
        ++stats_.connection_losses;
    }
    return error;
}

OpenResult SlmpTcpClient::open()
{
    close();
    const auto endpoint = std::format("{}:{}", options_.host, options_.port);
    const auto fail = [this](SlmpError error) {
        ++stats_.connect_failures;
        return OpenResult::failure(std::move(error));
    };

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* resolved = nullptr;
    // Blocking resolution without its own deadline (as in FinsUdpClient); use an IPv4 address in
    // the configuration to avoid a DNS dependency.
    const int status = ::getaddrinfo(options_.host.c_str(), nullptr, &hints, &resolved);
    if (status != 0 || resolved == nullptr) {
        return fail(make_error(SlmpErrorKind::ConnectFailed,
                               std::format("cannot resolve '{}' to an IPv4 address: {}",
                                           options_.host, ::gai_strerror(status))));
    }
    sockaddr_in peer{};
    std::memcpy(&peer, resolved->ai_addr, sizeof(peer));
    ::freeaddrinfo(resolved);
    peer.sin_port = htons(options_.port);

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        const int error = errno;
        return fail(
            make_error(SlmpErrorKind::ConnectFailed, "socket(): " + errno_text(error), error));
    }
    const auto fail_closing = [&fail, fd](SlmpError error) {
        ::close(fd);
        return fail(std::move(error));
    };

    // Non-blocking connect, bounded by connect_timeout. EINTR means the connection attempt
    // continues asynchronously, exactly like EINPROGRESS.
    if (::connect(fd, as_sockaddr(peer), sizeof(peer)) != 0) {
        if (errno != EINPROGRESS && errno != EINTR) {
            const int error = errno;
            return fail_closing(
                make_error(SlmpErrorKind::ConnectFailed,
                           std::format("connect({}): {}", endpoint, errno_text(error)), error));
        }
        int wait_error = 0;
        const auto outcome =
            wait_for(fd, POLLOUT, Clock::now() + options_.connect_timeout, wait_error);
        if (outcome == WaitOutcome::Deadline) {
            return fail_closing(make_error(SlmpErrorKind::ConnectFailed,
                                           std::format("connect({}) timed out after {} ms",
                                                       endpoint, options_.connect_timeout.count()),
                                           ETIMEDOUT));
        }
        if (outcome == WaitOutcome::Failed) {
            return fail_closing(make_error(SlmpErrorKind::ConnectFailed,
                                           "poll() during connect: " + errno_text(wait_error),
                                           wait_error));
        }
        int so_error = 0;
        socklen_t length = sizeof(so_error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &length) != 0) {
            so_error = errno;
        }
        if (so_error != 0) {
            return fail_closing(make_error(
                SlmpErrorKind::ConnectFailed,
                std::format("connect({}): {}", endpoint, errno_text(so_error)), so_error));
        }
    }

    // Small request/response frames: send each request at once. Failure only costs latency.
    const int enable = 1;
    static_cast<void>(::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable)));

    fd_ = fd;
    ++stats_.connects;
    return OpenResult::success(std::monostate{});
}

std::optional<SlmpError> SlmpTcpClient::check_idle_connection()
{
    while (true) {
        pollfd descriptor{.fd = fd_, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&descriptor, 1, 0);
        if (ready == 0) {
            return std::nullopt; // nothing pending, peer has not closed
        }
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int error = errno;
            return drop_connection(make_error(SlmpErrorKind::ReceiveFailed,
                                              "poll() before request: " + errno_text(error),
                                              error));
        }
        std::uint8_t byte = 0;
        const auto peeked = ::recv(fd_, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (peeked == 0) {
            return drop_connection(make_error(SlmpErrorKind::ConnectionClosed,
                                              "PLC closed the connection while idle"));
        }
        if (peeked > 0) {
            ++stats_.malformed_responses;
            return drop_connection(
                make_error(SlmpErrorKind::MalformedResponse,
                           "unsolicited data pending on the idle connection (stream out of step); "
                           "connection closed, nothing sent"));
        }
        const int error = errno;
        if (error == EINTR) {
            continue;
        }
        if (would_block(error)) {
            return std::nullopt; // spurious readiness
        }
        return drop_connection(make_error(SlmpErrorKind::ReceiveFailed,
                                          "recv() before request: " + errno_text(error), error));
    }
}

std::optional<SlmpError> SlmpTcpClient::send_all(std::span<const std::uint8_t> bytes,
                                                 Clock::time_point deadline)
{
    std::size_t offset = 0;
    // Any byte written means the PLC may have seen (part of) the request.
    const auto failed = [this, &offset](SlmpError error) {
        error.request_sent = offset > 0;
        return drop_connection(std::move(error));
    };
    while (offset < bytes.size()) {
        const auto sent =
            ::send(fd_, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        const int error = sent < 0 ? errno : EIO;
        if (error == EINTR) {
            continue;
        }
        if (!would_block(error)) {
            return failed(make_error(SlmpErrorKind::SendFailed,
                                     std::format("send() after {} of {} bytes: {}", offset,
                                                 bytes.size(), errno_text(error)),
                                     error));
        }
        int wait_error = 0;
        const auto outcome = wait_for(fd_, POLLOUT, deadline, wait_error);
        if (outcome == WaitOutcome::Deadline) {
            ++stats_.timeouts;
            return failed(make_error(SlmpErrorKind::Timeout,
                                     std::format("request not sent within {} ms ({} of {} bytes)",
                                                 options_.timeout.count(), offset, bytes.size())));
        }
        if (outcome == WaitOutcome::Failed) {
            return failed(make_error(SlmpErrorKind::SendFailed,
                                     "poll() while sending: " + errno_text(wait_error),
                                     wait_error));
        }
    }
    return std::nullopt;
}

std::optional<SlmpError> SlmpTcpClient::receive_exact(std::span<std::uint8_t> out,
                                                      Clock::time_point deadline,
                                                      std::size_t received_before,
                                                      std::size_t expected_total)
{
    std::size_t offset = 0;
    const auto progress = [&] {
        return std::format("{} of {} response bytes received", received_before + offset,
                           expected_total);
    };
    while (offset < out.size()) {
        const auto received = ::recv(fd_, out.data() + offset, out.size() - offset, MSG_DONTWAIT);
        if (received > 0) {
            offset += static_cast<std::size_t>(received);
            continue;
        }
        if (received == 0) {
            return drop_connection(make_error(SlmpErrorKind::ConnectionClosed,
                                              "PLC closed the connection (" + progress() + ")"));
        }
        const int error = errno;
        if (error == EINTR) {
            continue;
        }
        if (!would_block(error)) {
            return drop_connection(
                make_error(SlmpErrorKind::ReceiveFailed,
                           "recv(): " + errno_text(error) + " (" + progress() + ")", error));
        }
        int wait_error = 0;
        const auto outcome = wait_for(fd_, POLLIN, deadline, wait_error);
        if (outcome == WaitOutcome::Deadline) {
            ++stats_.timeouts;
            return drop_connection(make_error(SlmpErrorKind::Timeout,
                                              std::format("no complete response within {} ms ({})",
                                                          options_.timeout.count(), progress())));
        }
        if (outcome == WaitOutcome::Failed) {
            return drop_connection(make_error(SlmpErrorKind::ReceiveFailed,
                                              "poll() while receiving: " + errno_text(wait_error),
                                              wait_error));
        }
    }
    return std::nullopt;
}

DReadResult SlmpTcpClient::read_d_words(std::uint32_t start, std::span<std::uint16_t> out)
{
    if (out.empty() || out.size() > kMaxWordsPerRead) {
        return DReadResult::failure(
            make_error(SlmpErrorKind::InvalidRequest, std::format("word count {} is outside 1..{}",
                                                                  out.size(), kMaxWordsPerRead)));
    }
    const auto count = static_cast<std::uint16_t>(out.size());
    if (const auto problem = validate_d_read(start, count, options_.limits)) {
        return DReadResult::failure(make_error(
            SlmpErrorKind::InvalidRequest,
            std::format("D read D{}+{} rejected: {} (max_words_per_read {}, d_area_words {})",
                        start, count, to_string(*problem), options_.limits.max_words_per_read,
                        options_.limits.d_area_words)));
    }
    if (!is_open()) {
        return DReadResult::failure(make_error(SlmpErrorKind::NotOpen, "client is not open"));
    }
    if (auto error = check_idle_connection()) {
        return DReadResult::failure(std::move(*error));
    }

    const auto request =
        encode_d_read_request(options_.route, options_.monitoring_timer, start, count);
    const auto deadline = Clock::now() + options_.timeout;
    if (auto error = send_all(request, deadline)) {
        return DReadResult::failure(std::move(*error));
    }
    ++stats_.requests_sent;
    const auto failed = [](SlmpError error) {
        error.request_sent = true;
        return DReadResult::failure(std::move(error));
    };

    const ExpectedDReadResponse expected{.route = options_.route, .word_count = count};
    const std::span<std::uint8_t> buffer{receive_buffer_};
    const auto header = buffer.first(kHeaderSize);
    if (auto error = receive_exact(header, deadline, 0, kHeaderSize)) {
        return failed(std::move(*error));
    }
    const auto checked = check_response_header(header, expected);
    const auto announced = checked.data_length; // always set for a complete 9-byte header
    if (!checked.ok() || !announced) {
        ++stats_.malformed_responses;
        return failed(drop_connection(make_error(
            SlmpErrorKind::MalformedResponse,
            std::format("{} in response header [{}] to D{}+{} (expected subheader D0 00, {}, data "
                        "length 2..{})",
                        to_string(checked.issue), hex_bytes(header), start, count,
                        route_text(options_.route), max_response_data_length(expected)))));
    }

    const std::size_t data_length = *announced;
    const auto data = buffer.subspan(kHeaderSize, data_length);
    if (auto error = receive_exact(data, deadline, kHeaderSize, kHeaderSize + data_length)) {
        return failed(std::move(*error));
    }

    const auto result = classify_d_read_response_data(data, expected, out);
    switch (result.disposition) {
    case ResponseDisposition::Accepted:
        ++stats_.responses_accepted;
        return DReadResult::success(DReadInfo{.start = start, .count = count});
    case ResponseDisposition::EndCodeError: {
        ++stats_.end_code_errors;
        std::string detail = std::format("PLC reported SLMP end code 0x{:04X} for D{}+{}",
                                         result.end_code.value_or(0), start, count);
        if (const auto& info = result.error_information) {
            detail += std::format(" (error information: {}, command 0x{:04X}, subcommand 0x{:04X})",
                                  route_text(info->route), info->command, info->subcommand);
        }
        // The frame was consumed completely: the connection stays usable.
        return failed(
            make_error(SlmpErrorKind::EndCode, std::move(detail), std::nullopt, result.end_code));
    }
    case ResponseDisposition::Malformed:
        break;
    }
    ++stats_.malformed_responses;
    return failed(drop_connection(make_error(
        SlmpErrorKind::MalformedResponse,
        std::format("{}: response data length {} for D{}+{} (expected {})", to_string(result.issue),
                    data_length, start, count, kEndCodeSize + 2 * std::size_t{count}))));
}

} // namespace ieg::slmp
