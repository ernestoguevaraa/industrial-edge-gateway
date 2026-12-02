#pragma once

#include "ieg/fins/fins_client.hpp"
#include "ieg/fins/fins_frame.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

// Read-only FINS/UDP client over plain POSIX sockets (IPv4). No third-party dependency.
namespace ieg::fins {

struct FinsUdpClientOptions
{
    // PLC host name or IPv4 address, resolved (IPv4 only) by open().
    std::string host;
    // PLC FINS/UDP port; responses are accepted only from host:port.
    std::uint16_t port{kDefaultUdpPort};
    // Local UDP port to bind; 0 = ephemeral. Some FINS Ethernet units answer to a fixed port
    // (often 9600) instead of the request's source port; then configure that port here.
    std::uint16_t local_port{0};
    // FINS addressing: PLC = destination, gateway = source. Node numbers 1..254, networks 0..127.
    FinsRoute route;
    // Deadline for one request (send + matching response), 1..60000 ms.
    std::chrono::milliseconds timeout{1000};
    DmReadLimits limits;
    // SID of the first request (1..255); later requests increment, wrapping 255 -> 1.
    std::uint8_t first_sid{0x01};
};

// Throws std::invalid_argument listing every problem of `options`.
void validate_options(const FinsUdpClientOptions& options);

// Counters for diagnostics and tests (monotonic over the client's lifetime).
struct FinsClientStats
{
    std::uint64_t requests_sent{};
    std::uint64_t responses_accepted{};
    std::uint64_t timeouts{};
    std::uint64_t malformed_responses{};
    std::uint64_t end_code_errors{};
    // Datagrams discarded while waiting (wrong sender, foreign route/SID/command, ...).
    std::uint64_t discarded_datagrams{};
    // Datagrams that were already queued before a request was sent (late/duplicate responses).
    std::uint64_t drained_datagrams{};

    friend bool operator==(const FinsClientStats&, const FinsClientStats&) = default;
};

// IFinsClient over one unconnected UDP socket.
//
// Correlation: each request gets a new SID; before sending, datagrams already queued on the
// socket are drained (they can only be late or duplicate answers). While waiting, a datagram is
// discarded unless it comes from the configured host:port and classify_dm_read_response() does
// not call it Foreign; the request completes on the first attributable datagram or on timeout.
class FinsUdpClient final : public IFinsClient
{
public:
    // Validates the options (throws std::invalid_argument); does not open the socket.
    explicit FinsUdpClient(FinsUdpClientOptions options);
    ~FinsUdpClient() override;

    FinsUdpClient(const FinsUdpClient&) = delete;
    FinsUdpClient& operator=(const FinsUdpClient&) = delete;
    FinsUdpClient(FinsUdpClient&&) = delete;
    FinsUdpClient& operator=(FinsUdpClient&&) = delete;

    [[nodiscard]] OpenResult open() override;
    [[nodiscard]] bool is_open() const noexcept override;
    [[nodiscard]] DmReadResult read_dm_words(std::uint16_t start,
                                             std::span<std::uint16_t> out) override;
    void close() noexcept override;

    [[nodiscard]] const FinsUdpClientOptions& options() const noexcept { return options_; }
    [[nodiscard]] const FinsClientStats& stats() const noexcept { return stats_; }
    // The SID the next request will use.
    [[nodiscard]] std::uint8_t next_sid() const noexcept { return next_sid_; }

private:
    std::uint8_t allocate_sid() noexcept;
    void drain_pending() noexcept;
    [[nodiscard]] std::optional<FinsError> send_request(std::uint8_t sid, std::uint16_t start,
                                                        std::uint16_t count) const;
    [[nodiscard]] DmReadResult await_response(const ExpectedDmResponse& expected,
                                              std::uint16_t start, std::span<std::uint16_t> out);
    [[nodiscard]] DmReadResult complete(const ResponseClassification& result,
                                        const ExpectedDmResponse& expected, std::uint16_t start,
                                        std::size_t datagram_size, std::uint32_t discarded);

    FinsUdpClientOptions options_;
    int fd_{-1};
    // Resolved PLC endpoint, both in network byte order.
    std::uint32_t peer_address_{};
    std::uint16_t peer_port_{};
    std::uint8_t next_sid_;
    FinsClientStats stats_;
    std::vector<std::uint8_t> receive_buffer_;
};

} // namespace ieg::fins
