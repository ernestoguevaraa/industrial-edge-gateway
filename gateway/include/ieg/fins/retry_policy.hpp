#pragma once

#include "ieg/fins/fins_client.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

// Retry and backoff policy for read-only FINS DM reads (docs/MVP4_FINS_DESIGN.md §10).
//
// Memory Area Read (01 01) has no side effects, but retries still cost PLC and network load, so
// every retry is bounded and explicit:
//  - within one poll cycle, only failures that a repetition can plausibly fix (a lost datagram)
//    are retried immediately, at most max_attempts times in total;
//  - across poll cycles, consecutive failed cycles stretch the polling interval (backoff), so an
//    unreachable or refusing PLC is not polled at full rate.
// Nonzero FINS end codes are never turned into success. By default none is retried immediately:
// this module does not ship a vendor end-code table. An operator can list end codes (after
// checking W342 for the installed device) that are transient and may be retried at once.
namespace ieg::fins {

// Where a failure comes from; determines the default action.
enum class FailureClass : std::uint8_t
{
    Request,     // InvalidRequest: rejected before sending; a configuration/program error
    Socket,      // NotOpen, SocketError, ReceiveFailed: the local socket must be (re)opened
    Transport,   // SendFailed: the OS could not send (no route, no buffer, ...)
    NoResponse,  // Timeout: nothing attributable arrived (lost request or response, PLC down)
    Protocol,    // MalformedResponse: the PLC's answer does not fit the request
    PlcReported, // EndCode: the PLC answered with a nonzero end code
};

// What the caller should do after a failed attempt.
enum class RetryAction : std::uint8_t
{
    RetryNow,  // send the read again in this cycle (new SID), after retry_delay
    NextCycle, // report the failure; try again at the next (possibly backed-off) poll
    Reopen,    // report the failure; reopen the client before the next attempt
    Abandon,   // report the failure; repeating the same request cannot succeed
};

[[nodiscard]] std::string_view to_string(FailureClass failure) noexcept;
[[nodiscard]] std::string_view to_string(RetryAction action) noexcept;

// Matches an end code when (end_code & mask) == value, e.g. {0xFFFF, 0x1234} for exactly 0x1234
// or {0xFF00, 0x0200} for every 0x02xx code. Only codes an operator verified as transient in the
// vendor documentation belong here.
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

struct RetryPolicy
{
    // Attempts per read within one poll cycle, including the first (1 = never retry at once).
    std::uint8_t max_attempts{2};
    // Pause before an immediate retry (0 allowed).
    std::chrono::milliseconds retry_delay{100};
    // End codes that may be retried immediately (default: none).
    std::vector<EndCodeRule> retryable_end_codes;
    // Cross-cycle backoff: after this many consecutive failed cycles the poll interval grows to
    // max(poll_interval, min(backoff_initial * 2^(n - threshold), backoff_max)).
    std::uint32_t failed_cycles_before_backoff{3};
    std::chrono::milliseconds backoff_initial{1'000};
    std::chrono::milliseconds backoff_max{60'000};

    friend bool operator==(const RetryPolicy&, const RetryPolicy&) = default;
};

// Throws std::invalid_argument listing every problem: max_attempts 1..5, retry_delay 0..5000 ms,
// end-code rules with a nonzero mask, value within the mask and not matching 0x0000 (success is
// never a failure), threshold >= 1, 0 < backoff_initial <= backoff_max <= 1 h.
void validate_policy(const RetryPolicy& policy);

// Class and default action of a failure, independent of how many attempts were made.
struct FailureDecision
{
    FailureClass failure_class{FailureClass::NoResponse};
    RetryAction action{RetryAction::NextCycle};

    friend bool operator==(const FailureDecision&, const FailureDecision&) = default;
};

//   InvalidRequest      -> Request,     Abandon
//   NotOpen/SocketError -> Socket,      Reopen
//   ReceiveFailed       -> Socket,      Reopen
//   SendFailed          -> Transport,   NextCycle
//   Timeout             -> NoResponse,  RetryNow
//   MalformedResponse   -> Protocol,    NextCycle
//   EndCode             -> PlcReported, RetryNow if a retryable_end_codes rule matches, else
//                                       NextCycle
[[nodiscard]] FailureDecision classify_failure(const FinsError& error,
                                               const RetryPolicy& policy) noexcept;

// The action after attempt number `attempts_made` (1-based) failed with `error`: RetryNow becomes
// NextCycle once max_attempts attempts were made.
[[nodiscard]] RetryAction next_action(const FinsError& error, unsigned attempts_made,
                                      const RetryPolicy& policy) noexcept;

// Upper bound of one read_dm_words_with_retry() call without stop:
// max_attempts * timeout + (max_attempts - 1) * retry_delay. The acquisition source must keep it
// below its poll interval.
[[nodiscard]] std::chrono::milliseconds
worst_case_read_duration(std::chrono::milliseconds timeout, const RetryPolicy& policy) noexcept;

// The delay until the next poll after `consecutive_failed_cycles` failed cycles in a row.
[[nodiscard]] std::chrono::milliseconds next_poll_delay(std::chrono::milliseconds poll_interval,
                                                        unsigned consecutive_failed_cycles,
                                                        const RetryPolicy& policy) noexcept;

// Interruptible pause used between attempts; returns false if the caller is stopping.
using RetryWait = std::function<bool(std::chrono::milliseconds)>;

struct RetriedRead
{
    DmReadResult result;
    unsigned attempts{};
    // For a failure: NextCycle, Reopen or Abandon (never RetryNow). Unused for success.
    RetryAction action{RetryAction::NextCycle};
    // The wait between attempts was interrupted (result is the last failure).
    bool stopped{false};
};

// Reads through `client` applying the policy's immediate retries. Each attempt is a complete
// read_dm_words() call and therefore uses a new SID; `out` is only written by a successful
// attempt. `wait` is called with retry_delay before every immediate retry (also for 0 ms, so a
// stop request is always honoured); an empty `wait` retries without pausing. The client is never
// reopened here (Reopen is returned to the caller).
[[nodiscard]] RetriedRead read_dm_words_with_retry(IFinsClient& client, std::uint16_t start,
                                                   std::span<std::uint16_t> out,
                                                   const RetryPolicy& policy,
                                                   const RetryWait& wait);

} // namespace ieg::fins
