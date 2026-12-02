#include "ieg/fins/retry_policy.hpp"

#include "common/backoff.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>

namespace ieg::fins {
namespace {

constexpr std::chrono::milliseconds kMaxBackoff{3'600'000};

} // namespace

std::string_view to_string(FailureClass failure) noexcept
{
    switch (failure) {
    case FailureClass::Request:
        return "request";
    case FailureClass::Socket:
        return "socket";
    case FailureClass::Transport:
        return "transport";
    case FailureClass::NoResponse:
        return "no_response";
    case FailureClass::Protocol:
        return "protocol";
    case FailureClass::PlcReported:
        return "plc_reported";
    }
    return "unknown";
}

std::string_view to_string(RetryAction action) noexcept
{
    switch (action) {
    case RetryAction::RetryNow:
        return "retry_now";
    case RetryAction::NextCycle:
        return "next_cycle";
    case RetryAction::Reopen:
        return "reopen";
    case RetryAction::Abandon:
        return "abandon";
    }
    return "unknown";
}

void validate_policy(const RetryPolicy& policy)
{
    std::string errors;
    if (policy.max_attempts == 0 || policy.max_attempts > kMaxAttemptsLimit) {
        errors += std::format("\n - max_attempts must be 1..{}", kMaxAttemptsLimit);
    }
    if (policy.retry_delay < std::chrono::milliseconds::zero() ||
        policy.retry_delay > kMaxRetryDelay) {
        errors += std::format("\n - retry_delay must be 0..{} ms", kMaxRetryDelay.count());
    }
    for (const auto& rule : policy.retryable_end_codes) {
        if (rule.mask == 0 || (rule.value & static_cast<std::uint16_t>(~rule.mask)) != 0 ||
            rule.matches(0x0000)) {
            errors +=
                std::format("\n - invalid retryable end-code rule mask 0x{:04X} value 0x{:04X}"
                            " (mask nonzero, value within mask, must not match 0x0000)",
                            rule.mask, rule.value);
        }
    }
    if (policy.failed_cycles_before_backoff == 0) {
        errors += "\n - failed_cycles_before_backoff must be at least 1";
    }
    if (policy.backoff_initial <= std::chrono::milliseconds::zero() ||
        policy.backoff_max < policy.backoff_initial || policy.backoff_max > kMaxBackoff) {
        errors += "\n - backoff delays must satisfy 0 < initial <= max <= 3600000 ms";
    }
    if (!errors.empty()) {
        throw std::invalid_argument("invalid FINS retry policy:" + errors);
    }
}

FailureDecision classify_failure(const FinsError& error, const RetryPolicy& policy) noexcept
{
    switch (error.kind) {
    case FinsErrorKind::InvalidRequest:
        return {.failure_class = FailureClass::Request, .action = RetryAction::Abandon};
    case FinsErrorKind::NotOpen:
    case FinsErrorKind::SocketError:
    case FinsErrorKind::ReceiveFailed:
        return {.failure_class = FailureClass::Socket, .action = RetryAction::Reopen};
    case FinsErrorKind::SendFailed:
        return {.failure_class = FailureClass::Transport, .action = RetryAction::NextCycle};
    case FinsErrorKind::Timeout:
        return {.failure_class = FailureClass::NoResponse, .action = RetryAction::RetryNow};
    case FinsErrorKind::MalformedResponse:
        return {.failure_class = FailureClass::Protocol, .action = RetryAction::NextCycle};
    case FinsErrorKind::EndCode: {
        const bool retryable =
            error.end_code &&
            std::ranges::any_of(policy.retryable_end_codes, [&error](const EndCodeRule& rule) {
                return rule.matches(*error.end_code);
            });
        return {.failure_class = FailureClass::PlcReported,
                .action = retryable ? RetryAction::RetryNow : RetryAction::NextCycle};
    }
    }
    return {.failure_class = FailureClass::Protocol, .action = RetryAction::NextCycle};
}

RetryAction next_action(const FinsError& error, unsigned attempts_made,
                        const RetryPolicy& policy) noexcept
{
    const auto action = classify_failure(error, policy).action;
    if (action == RetryAction::RetryNow && attempts_made >= policy.max_attempts) {
        return RetryAction::NextCycle;
    }
    return action;
}

std::chrono::milliseconds worst_case_read_duration(std::chrono::milliseconds timeout,
                                                   const RetryPolicy& policy) noexcept
{
    const auto attempts = std::max<std::chrono::milliseconds::rep>(policy.max_attempts, 1);
    return timeout * attempts + policy.retry_delay * (attempts - 1);
}

std::chrono::milliseconds next_poll_delay(std::chrono::milliseconds poll_interval,
                                          unsigned consecutive_failed_cycles,
                                          const RetryPolicy& policy) noexcept
{
    if (consecutive_failed_cycles < policy.failed_cycles_before_backoff) {
        return poll_interval;
    }
    const auto backoff =
        ieg::detail::backoff_delay(consecutive_failed_cycles - policy.failed_cycles_before_backoff,
                                   policy.backoff_initial, policy.backoff_max);
    return std::max(poll_interval, backoff);
}

RetriedRead read_dm_words_with_retry(IFinsClient& client, std::uint16_t start,
                                     std::span<std::uint16_t> out, const RetryPolicy& policy,
                                     const RetryWait& wait)
{
    unsigned attempts = 0;
    while (true) {
        ++attempts;
        auto result = client.read_dm_words(start, out);
        if (result.ok()) {
            return RetriedRead{.result = std::move(result),
                               .attempts = attempts,
                               .action = RetryAction::NextCycle,
                               .stopped = false};
        }
        const auto action = next_action(result.error(), attempts, policy);
        if (action != RetryAction::RetryNow) {
            return RetriedRead{.result = std::move(result),
                               .attempts = attempts,
                               .action = action,
                               .stopped = false};
        }
        if (wait && !wait(policy.retry_delay)) {
            return RetriedRead{.result = std::move(result),
                               .attempts = attempts,
                               .action = RetryAction::NextCycle,
                               .stopped = true};
        }
    }
}

} // namespace ieg::fins
