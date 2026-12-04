#pragma once

#include "ieg/slmp/slmp_client.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

// Retry, reconnect and backoff policy for read-only SLMP D reads over TCP
// (docs/MVP5_SLMP_DESIGN.md §10).
//
// TCP already retransmits lost segments, and SlmpTcpClient closes the connection after every
// failure that can leave the byte stream out of step (timeout, malformed response, OS error, peer
// close). So unlike FINS/UDP, a timeout is never repeated at once: the PLC did not answer a request
// it received, and the connection is gone. The policy distinguishes:
//  - a stale connection found *before anything was sent* (typically closed by the PLC's idle or
//    alive-check timeout between two polls): reconnecting and repeating the read once is safe
//    and cheap, so no data is lost for it;
//  - operator-listed end codes that are known to be transient: repeated on the same connection,
//    bounded by max_attempts (by default no end code is listed: this module ships no vendor
//    end-code table);
//  - every other connection failure: the cycle ends and the acquisition source reconnects at the
//    next cycle, which consecutive failed cycles stretch (backoff).
// Reconnection is always decided and performed by the acquisition source; the client never
// reconnects by itself. Nonzero end codes are never turned into success.
namespace ieg::slmp {

// Where a failure comes from.
enum class FailureClass : std::uint8_t
{
    Request,     // InvalidRequest: rejected before sending; a configuration/program error
    Connection,  // NotOpen, ConnectFailed, SendFailed, ReceiveFailed, ConnectionClosed
    NoResponse,  // Timeout: the PLC did not answer in time (the connection was closed)
    Protocol,    // MalformedResponse: the stream was out of step (the connection was closed)
    PlcReported, // EndCode: the PLC answered with a nonzero end code (the connection is intact)
};

// What the caller should do after a failed attempt.
enum class RetryAction : std::uint8_t
{
    RetryNow,     // repeat the read on the same connection in this cycle, after retry_delay
    ReconnectNow, // nothing was sent and the connection was stale: reopen, then repeat the read
    NextCycle,    // report the failure for this read; the connection is intact, continue the cycle
    Reconnect,    // report the failure; the connection is gone: end the cycle, reopen at the next
    Abandon,      // report the failure; repeating the same request cannot succeed
};

[[nodiscard]] std::string_view to_string(FailureClass failure) noexcept;
[[nodiscard]] std::string_view to_string(RetryAction action) noexcept;

// Matches an end code when (end_code & mask) == value, e.g. {0xFFFF, 0xC059} for exactly 0xC059.
// Only codes an operator verified as transient in the PLC/module manual belong here.
struct EndCodeRule
{
    std::uint16_t mask{0xFFFF};
    std::uint16_t value{};

    [[nodiscard]] constexpr bool matches(std::uint16_t end_code) const noexcept
    {
        return (end_code & mask) == value;
    }

    friend bool operator==(const EndCodeRule&, const EndCodeRule&) = default;
};

inline constexpr std::uint8_t kMaxAttemptsLimit = 5;
inline constexpr std::chrono::milliseconds kMaxRetryDelay{5'000};
// Immediate reconnects of one read after a stale connection (nothing sent).
inline constexpr unsigned kMaxStaleReconnectsPerRead = 1;

struct RetryPolicy
{
    // Requests per read within one poll cycle that reach the PLC, including the first
    // (1 = never repeat). Only listed end codes are repeated. A stale-connection reconnect does
    // not count: its failed attempt sent nothing.
    std::uint8_t max_attempts{2};
    // Pause before repeating a listed end code (0 allowed).
    std::chrono::milliseconds retry_delay{100};
    // End codes that may be repeated at once (default: none).
    std::vector<EndCodeRule> retryable_end_codes;
    // Cross-cycle backoff: after this many consecutive failed cycles the poll interval grows to
    // max(poll_interval, min(backoff_initial * 2^(n - threshold), backoff_max)). Failed cycles
    // include cycles whose connect failed, so this is also the reconnect backoff.
    std::uint32_t failed_cycles_before_backoff{3};
    std::chrono::milliseconds backoff_initial{1'000};
    std::chrono::milliseconds backoff_max{60'000};

    friend bool operator==(const RetryPolicy&, const RetryPolicy&) = default;
};

// Throws std::invalid_argument listing every problem: max_attempts 1..5, retry_delay 0..5000 ms,
// end-code rules with a nonzero mask, value within the mask and not matching 0x0000 (success is
// never a failure), threshold >= 1, 0 < backoff_initial <= backoff_max <= 1 h.
void validate_policy(const RetryPolicy& policy);

struct FailureDecision
{
    FailureClass failure_class{FailureClass::NoResponse};
    RetryAction action{RetryAction::Reconnect};

    friend bool operator==(const FailureDecision&, const FailureDecision&) = default;
};

// Class and default action of a failure, independent of how many attempts were made:
//   InvalidRequest                  -> Request,     Abandon
//   NotOpen, ConnectFailed          -> Connection,  Reconnect
//   SendFailed, ReceiveFailed,
//   ConnectionClosed                -> Connection,  ReconnectNow if !request_sent, else Reconnect
//   Timeout                         -> NoResponse,  Reconnect
//   MalformedResponse               -> Protocol,    ReconnectNow if !request_sent (unsolicited
//                                                   bytes on the idle connection), else Reconnect
//   EndCode                         -> PlcReported, RetryNow if a retryable_end_codes rule
//                                                   matches, else NextCycle
[[nodiscard]] FailureDecision classify_failure(const SlmpError& error,
                                               const RetryPolicy& policy) noexcept;

// What a read has done so far.
struct AttemptCount
{
    unsigned sent{};       // attempts whose request reached the connection (request_sent)
    unsigned reconnects{}; // immediate stale-connection reconnects

    friend bool operator==(const AttemptCount&, const AttemptCount&) = default;
};

// The action after a failed attempt: RetryNow becomes NextCycle once `made.sent` reached
// max_attempts; ReconnectNow becomes Reconnect once kMaxStaleReconnectsPerRead reconnects were
// made.
[[nodiscard]] RetryAction next_action(const SlmpError& error, const AttemptCount& made,
                                      const RetryPolicy& policy) noexcept;

// Upper bound of one read_d_words_with_retry() call without stop: max_attempts request timeouts,
// the pauses between them, and one stale-connection reconnect.
[[nodiscard]] std::chrono::milliseconds
worst_case_read_duration(std::chrono::milliseconds timeout,
                         std::chrono::milliseconds connect_timeout,
                         const RetryPolicy& policy) noexcept;

// The delay until the next poll after `consecutive_failed_cycles` failed cycles in a row.
[[nodiscard]] std::chrono::milliseconds next_poll_delay(std::chrono::milliseconds poll_interval,
                                                        unsigned consecutive_failed_cycles,
                                                        const RetryPolicy& policy) noexcept;

// Interruptible pause used before a repetition; returns false if the caller is stopping.
using RetryWait = std::function<bool(std::chrono::milliseconds)>;
// Re-opens the client on behalf of the acquisition source (which reports the status); `cause` is
// the stale-connection failure that triggered it.
using ReopenClient = std::function<OpenResult(const SlmpError& cause)>;

struct RetriedRead
{
    DReadResult result;
    AttemptCount made;
    // For a failure: NextCycle, Reconnect or Abandon (never RetryNow/ReconnectNow). Unused for
    // success.
    RetryAction action{RetryAction::NextCycle};
    // The wait before a repetition was interrupted (result is the last failure).
    bool stopped{false};
};

// Reads through `client` applying the policy: listed end codes are repeated on the same
// connection after `wait(retry_delay)`; a stale connection is reopened through `reconnect` (after
// `wait(0)`, so a stop request is honoured) and the read repeated. If `reconnect` fails, its error
// becomes the result with action Reconnect. An empty `wait` never pauses; an empty `reconnect`
// turns ReconnectNow into Reconnect. `out` is only written by a successful attempt.
[[nodiscard]] RetriedRead read_d_words_with_retry(ISlmpClient& client, std::uint32_t start,
                                                  std::span<std::uint16_t> out,
                                                  const RetryPolicy& policy, const RetryWait& wait,
                                                  const ReopenClient& reconnect);

} // namespace ieg::slmp
