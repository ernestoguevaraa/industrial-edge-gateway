#include "ieg/fins/fins_udp_client.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ieg::fins {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kMaxTimeout = std::chrono::milliseconds{60'000};
// Larger than any IPv4 UDP payload (65507), so a datagram is never silently truncated.
constexpr std::size_t kReceiveBufferSize = 65'536;
// Bound on draining queued datagrams before a request, so a flood cannot stall the caller.
constexpr int kMaxDrainPerRequest = 1024;

constexpr bool valid_node(std::uint8_t node) noexcept
{
    return node >= 1 && node <= 254;
}

std::string errno_text(int error)
{
    return std::string{std::strerror(error)}; // NOLINT(concurrency-mt-unsafe): diagnostics only
}

FinsError make_error(FinsErrorKind kind, std::string detail,
                     std::optional<int> system_errno = std::nullopt,
                     std::optional<std::uint16_t> end_code = std::nullopt)
{
    return FinsError{.kind = kind,
                     .end_code = end_code,
                     .system_errno = system_errno,
                     .detail = std::move(detail)};
}

// POSIX socket calls take `sockaddr*`; sockaddr_in is the specified IPv4 variant of it.
const sockaddr* as_sockaddr(const sockaddr_in& address) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX sockaddr API.
    return reinterpret_cast<const sockaddr*>(&address);
}

sockaddr* as_sockaddr(sockaddr_in& address) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX sockaddr API.
    return reinterpret_cast<sockaddr*>(&address);
}

enum class WaitOutcome : std::uint8_t
{
    Readable,
    Deadline,
    Failed,
};

// Waits until `fd` is readable or `deadline` passes; retries EINTR. Sets `error` on Failed.
WaitOutcome wait_readable(int fd, Clock::time_point deadline, int& error) noexcept
{
    while (true) {
        const auto remaining = deadline - Clock::now();
        if (remaining <= Clock::duration::zero()) {
            return WaitOutcome::Deadline;
        }
        pollfd descriptor{.fd = fd, .events = POLLIN, .revents = 0};
        const auto wait = std::chrono::ceil<std::chrono::milliseconds>(remaining);
        const int ready = ::poll(&descriptor, 1, static_cast<int>(wait.count()));
        if (ready > 0) {
            return WaitOutcome::Readable;
        }
        if (ready < 0 && errno != EINTR) {
            error = errno;
            return WaitOutcome::Failed;
        }
    }
}

} // namespace

void validate_options(const FinsUdpClientOptions& options)
{
    std::string errors;
    if (options.host.empty()) {
        errors += "\n - host must not be empty";
    }
    if (options.port == 0) {
        errors += "\n - port must be 1..65535";
    }
    if (options.timeout <= std::chrono::milliseconds::zero() || options.timeout > kMaxTimeout) {
        errors += "\n - timeout must be 1..60000 ms";
    }
    const auto& route = options.route;
    if (!valid_node(route.plc.node)) {
        errors += "\n - PLC (destination) FINS node must be 1..254";
    }
    if (!valid_node(route.gateway.node)) {
        errors += "\n - gateway (source) FINS node must be 1..254";
    }
    if (route.plc.network > kMaxNetwork || route.gateway.network > kMaxNetwork) {
        errors += "\n - FINS networks must be 0..127";
    }
    if (route.plc.network == route.gateway.network && route.plc.node == route.gateway.node) {
        errors += "\n - PLC and gateway must be different FINS nodes";
    }
    if (route.gateway_count > kMaxGatewayCount) {
        errors += "\n - gateway_count must be 0..7";
    }
    if (options.limits.max_words_per_read == 0 ||
        options.limits.max_words_per_read > kMaxDmWordsPerRead) {
        errors += std::format("\n - max_words_per_read must be 1..{}", kMaxDmWordsPerRead);
    }
    if (options.limits.dm_area_words == 0 || options.limits.dm_area_words > 65'536) {
        errors += "\n - dm_area_words must be 1..65536";
    }
    if (options.first_sid == 0) {
        errors += "\n - first_sid must be 1..255";
    }
    if (!errors.empty()) {
        throw std::invalid_argument("invalid FinsUdpClient options:" + errors);
    }
}

FinsUdpClient::FinsUdpClient(FinsUdpClientOptions options)
    : options_(std::move(options)), next_sid_(options_.first_sid)
{
    validate_options(options_);
}

FinsUdpClient::~FinsUdpClient()
{
    close();
}

bool FinsUdpClient::is_open() const noexcept
{
    return fd_ >= 0;
}

void FinsUdpClient::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

OpenResult FinsUdpClient::open()
{
    close();

    addrinfo hints{};
    hints.ai_family = AF_INET; // FINS/UDP addressing is IPv4
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* found = nullptr;
    const std::string service = std::to_string(options_.port);
    if (const int rc = ::getaddrinfo(options_.host.c_str(), service.c_str(), &hints, &found);
        rc != 0 || found == nullptr) {
        return OpenResult::failure(
            make_error(FinsErrorKind::SocketError, std::format("cannot resolve '{}' (IPv4): {}",
                                                               options_.host, ::gai_strerror(rc))));
    }
    if (found->ai_family != AF_INET || found->ai_addrlen < sizeof(sockaddr_in)) {
        ::freeaddrinfo(found);
        return OpenResult::failure(
            make_error(FinsErrorKind::SocketError,
                       std::format("'{}' did not resolve to IPv4", options_.host)));
    }
    sockaddr_in peer{};
    std::memcpy(&peer, found->ai_addr, sizeof(peer));
    ::freeaddrinfo(found);
    peer_address_ = peer.sin_addr.s_addr;
    peer_port_ = peer.sin_port;

    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        const int error = errno;
        return OpenResult::failure(
            make_error(FinsErrorKind::SocketError, "socket(): " + errno_text(error), error));
    }
    if (options_.local_port != 0) {
        const sockaddr_in local = [this] {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_ANY);
            address.sin_port = htons(options_.local_port);
            return address;
        }();
        if (::bind(fd, as_sockaddr(local), sizeof(local)) != 0) {
            const int error = errno;
            ::close(fd);
            return OpenResult::failure(make_error(
                FinsErrorKind::SocketError,
                std::format("bind(local UDP port {}): {}", options_.local_port, errno_text(error)),
                error));
        }
    }
    fd_ = fd;
    receive_buffer_.resize(kReceiveBufferSize);
    return OpenResult::success(std::monostate{});
}

std::uint8_t FinsUdpClient::allocate_sid() noexcept
{
    const auto sid = next_sid_;
    next_sid_ = next_sid_ == 0xFF ? std::uint8_t{0x01} : static_cast<std::uint8_t>(next_sid_ + 1U);
    return sid;
}

void FinsUdpClient::drain_pending() noexcept
{
    for (int i = 0; i < kMaxDrainPerRequest; ++i) {
        const auto received =
            ::recv(fd_, receive_buffer_.data(), receive_buffer_.size(), MSG_DONTWAIT);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            return; // EAGAIN: queue empty (or an error the next receive will report)
        }
        ++stats_.drained_datagrams;
    }
}

DmReadResult FinsUdpClient::read_dm_words(std::uint16_t start, std::span<std::uint16_t> out)
{
    if (out.empty() || out.size() > kMaxDmWordsPerRead) {
        return DmReadResult::failure(
            make_error(FinsErrorKind::InvalidRequest, std::format("word count {} is outside 1..{}",
                                                                  out.size(), kMaxDmWordsPerRead)));
    }
    const auto count = static_cast<std::uint16_t>(out.size());
    if (const auto problem = validate_dm_read(start, count, options_.limits)) {
        return DmReadResult::failure(make_error(
            FinsErrorKind::InvalidRequest,
            std::format("DM read D{}+{} rejected: {} (max_words_per_read {}, dm_area_words {})",
                        start, count, to_string(*problem), options_.limits.max_words_per_read,
                        options_.limits.dm_area_words)));
    }
    if (!is_open()) {
        return DmReadResult::failure(make_error(FinsErrorKind::NotOpen, "client is not open"));
    }

    drain_pending();
    const auto sid = allocate_sid();
    if (auto error = send_request(sid, start, count)) {
        return DmReadResult::failure(std::move(*error));
    }
    ++stats_.requests_sent;
    return await_response(
        ExpectedDmResponse{.route = options_.route, .sid = sid, .word_count = count}, start, out);
}

std::optional<FinsError> FinsUdpClient::send_request(std::uint8_t sid, std::uint16_t start,
                                                     std::uint16_t count) const
{
    const auto frame =
        encode_dm_read_request(make_request_header(options_.route, sid), start, count);
    const sockaddr_in peer = [this] {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = peer_address_;
        address.sin_port = peer_port_;
        return address;
    }();
    ssize_t sent = -1;
    while (true) {
        sent = ::sendto(fd_, frame.data(), frame.size(), 0, as_sockaddr(peer), sizeof(peer));
        if (sent >= 0 || errno != EINTR) {
            break;
        }
    }
    if (sent < 0) {
        const int error = errno;
        return make_error(FinsErrorKind::SendFailed, "sendto(): " + errno_text(error), error);
    }
    if (static_cast<std::size_t>(sent) != frame.size()) {
        return make_error(FinsErrorKind::SendFailed,
                          std::format("sendto() sent {} of {} bytes", sent, frame.size()));
    }
    return std::nullopt;
}

DmReadResult FinsUdpClient::await_response(const ExpectedDmResponse& expected, std::uint16_t start,
                                           std::span<std::uint16_t> out)
{
    const auto deadline = Clock::now() + options_.timeout;
    std::uint32_t discarded = 0;
    std::string_view last_discard_reason;
    const auto discard = [&](std::string_view reason) {
        ++stats_.discarded_datagrams;
        ++discarded;
        last_discard_reason = reason;
    };

    while (true) {
        int wait_error = 0;
        const auto waited = wait_readable(fd_, deadline, wait_error);
        if (waited == WaitOutcome::Deadline) {
            ++stats_.timeouts;
            std::string detail = std::format("no matching response within {} ms (SID 0x{:02X})",
                                             options_.timeout.count(), expected.sid);
            if (discarded > 0) {
                detail += std::format("; discarded {} datagram(s), last: {}", discarded,
                                      last_discard_reason);
            }
            return DmReadResult::failure(make_error(FinsErrorKind::Timeout, std::move(detail)));
        }
        if (waited == WaitOutcome::Failed) {
            return DmReadResult::failure(make_error(
                FinsErrorKind::ReceiveFailed, "poll(): " + errno_text(wait_error), wait_error));
        }

        sockaddr_in sender{};
        socklen_t sender_length = sizeof(sender);
        const auto received = ::recvfrom(fd_, receive_buffer_.data(), receive_buffer_.size(),
                                         MSG_DONTWAIT, as_sockaddr(sender), &sender_length);
        if (received < 0) {
            const int error = errno;
            if (error == EINTR || error == EAGAIN || error == EWOULDBLOCK) {
                continue;
            }
            return DmReadResult::failure(make_error(FinsErrorKind::ReceiveFailed,
                                                    "recvfrom(): " + errno_text(error), error));
        }
        if (sender.sin_family != AF_INET || sender.sin_addr.s_addr != peer_address_ ||
            sender.sin_port != peer_port_) {
            discard("unexpected_sender");
            continue;
        }

        const std::span<const std::uint8_t> datagram{receive_buffer_.data(),
                                                     static_cast<std::size_t>(received)};
        const auto result = classify_dm_read_response(datagram, expected, out);
        if (result.disposition == ResponseDisposition::Foreign) {
            discard(to_string(result.issue));
            continue;
        }
        return complete(result, expected, start, datagram.size(), discarded);
    }
}

DmReadResult FinsUdpClient::complete(const ResponseClassification& result,
                                     const ExpectedDmResponse& expected, std::uint16_t start,
                                     std::size_t datagram_size, std::uint32_t discarded)
{
    switch (result.disposition) {
    case ResponseDisposition::Accepted:
        ++stats_.responses_accepted;
        return DmReadResult::success(DmReadInfo{.start = start,
                                                .count = expected.word_count,
                                                .sid = expected.sid,
                                                .discarded_datagrams = discarded});
    case ResponseDisposition::EndCodeError:
        ++stats_.end_code_errors;
        return DmReadResult::failure(
            make_error(FinsErrorKind::EndCode,
                       std::format("PLC reported FINS end code 0x{:04X} for SID 0x{:02X}",
                                   result.end_code.value_or(0), expected.sid),
                       std::nullopt, result.end_code));
    case ResponseDisposition::Malformed:
    case ResponseDisposition::Foreign: // not passed here; treated as malformed defensively
        break;
    }
    ++stats_.malformed_responses;
    return DmReadResult::failure(
        make_error(FinsErrorKind::MalformedResponse,
                   std::format("{} response of {} bytes to SID 0x{:02X} (expected {} bytes)",
                               to_string(result.issue), datagram_size, expected.sid,
                               kResponsePrefixSize + 2 * std::size_t{expected.word_count})));
}

} // namespace ieg::fins
