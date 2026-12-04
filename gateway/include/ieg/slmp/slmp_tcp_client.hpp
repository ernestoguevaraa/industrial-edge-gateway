#pragma once

#include "ieg/slmp/slmp_client.hpp"
#include "ieg/slmp/slmp_frame.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

// Read-only SLMP 3E binary client over one TCP connection, plain POSIX sockets (IPv4). No
// third-party dependency.
namespace ieg::slmp {

struct SlmpTcpClientOptions
{
    // PLC host name or IPv4 address, resolved (IPv4 only) by open().
    std::string host;
    // The PLC's SLMP/MC protocol TCP port. SLMP has no standard port (it is set in the PLC's
    // Ethernet/open settings), so there is no default: 0 is rejected.
    std::uint16_t port{0};
    // Request destination. The defaults address the connected station's own CPU.
    SlmpRoute route;
    // SLMP monitoring timer (units of 250 ms, 1..65535) sent in every request: how long the
    // connected station may wait for the request destination. 0 ("wait indefinitely") is rejected.
    std::uint16_t monitoring_timer{kDefaultMonitoringTimer};
    // Deadline for establishing the TCP connection in open(), 1..60000 ms.
    std::chrono::milliseconds connect_timeout{1000};
    // Deadline for one request (send the whole request + receive the whole response),
    // 1..60000 ms.
    std::chrono::milliseconds timeout{1000};
    DReadLimits limits;
};

// Throws std::invalid_argument listing every problem of `options`.
void validate_options(const SlmpTcpClientOptions& options);

// Counters for diagnostics and tests (monotonic over the client's lifetime).
struct SlmpClientStats
{
    std::uint64_t connects{};            // successful open()
    std::uint64_t connect_failures{};    // failed open()
    std::uint64_t requests_sent{};       // requests written completely
    std::uint64_t responses_accepted{};  // successful reads
    std::uint64_t timeouts{};            // request deadline expired
    std::uint64_t malformed_responses{}; // framing/content violations (incl. unsolicited bytes)
    std::uint64_t end_code_errors{};     // nonzero end codes
    std::uint64_t connection_losses{};   // connections closed because of a failure

    friend bool operator==(const SlmpClientStats&, const SlmpClientStats&) = default;
};

// ISlmpClient over one TCP connection.
//
// Stream handling: TCP is a byte stream, so a response is assembled from as many recv() calls as
// needed: first the 9-byte header (subheader, routing echo, data length), which is validated
// before the announced data length is read, then exactly that many bytes. A response split across
// segments is reassembled; nothing beyond the announced frame is read.
//
// Correlation: 3E frames carry no serial number, so a response can only be attributed by order.
// Therefore the client keeps the stream in lock-step: before sending it checks that no bytes are
// pending (any pending byte would be a late or unsolicited response, so the connection is closed
// instead of guessing), and every failure that may leave unread response bytes behind (timeout,
// malformed response, OS error, peer close) closes the connection. Only InvalidRequest (nothing
// sent) and EndCode (frame consumed completely) keep it open. The owner re-opens.
class SlmpTcpClient final : public ISlmpClient
{
public:
    // Validates the options (throws std::invalid_argument); does not connect.
    explicit SlmpTcpClient(SlmpTcpClientOptions options);
    ~SlmpTcpClient() override;

    SlmpTcpClient(const SlmpTcpClient&) = delete;
    SlmpTcpClient& operator=(const SlmpTcpClient&) = delete;
    SlmpTcpClient(SlmpTcpClient&&) = delete;
    SlmpTcpClient& operator=(SlmpTcpClient&&) = delete;

    [[nodiscard]] OpenResult open() override;
    [[nodiscard]] bool is_open() const noexcept override;
    [[nodiscard]] DReadResult read_d_words(std::uint32_t start,
                                           std::span<std::uint16_t> out) override;
    void close() noexcept override;

    [[nodiscard]] const SlmpTcpClientOptions& options() const noexcept { return options_; }
    [[nodiscard]] const SlmpClientStats& stats() const noexcept { return stats_; }

private:
    using Clock = std::chrono::steady_clock;

    // Closes the connection after a failure and counts it; returns `error` for chaining.
    [[nodiscard]] SlmpError drop_connection(SlmpError error) noexcept;
    [[nodiscard]] std::optional<SlmpError> check_idle_connection();
    [[nodiscard]] std::optional<SlmpError> send_all(std::span<const std::uint8_t> bytes,
                                                    Clock::time_point deadline);
    // Receives exactly `out.size()` bytes. `received_before` only enriches diagnostics (bytes of
    // the same response already received).
    [[nodiscard]] std::optional<SlmpError> receive_exact(std::span<std::uint8_t> out,
                                                         Clock::time_point deadline,
                                                         std::size_t received_before,
                                                         std::size_t expected_total);

    SlmpTcpClientOptions options_;
    int fd_{-1};
    SlmpClientStats stats_;
    std::vector<std::uint8_t> receive_buffer_;
};

} // namespace ieg::slmp
