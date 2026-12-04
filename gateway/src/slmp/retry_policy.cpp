#include "ieg/slmp/retry_policy.hpp"

#include "common/backoff.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>

namespace ieg::slmp {
namespace {

constexpr std::chrono::milliseconds kMaxBackoff{3'600'000};

RetryAction unless_sent(const SlmpError& error) noexcept
{
    return error.request_sent ? RetryAction::Reconnect : RetryAction::ReconnectNow;
}

} // namespace

std::string_view to_string(FailureClass failure) noexcept
{
    switch (failure) {
    case FailureClass::Request:
        return "request";
    case FailureClass::Connection:
        return "connection";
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
    case RetryAction::ReconnectNow:
        return "reconnect_now";
    case RetryAction::NextCycle:
        return "next_cycle";
    case RetryAction::Reconnect:
        return "reconnect";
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
        throw std::invalid_argument("invalid SLMP retry policy:" + errors);
    }
}

FailureDecision classify_failure(const SlmpError& error, const RetryPolicy& policy) noexcept
{
    switch (error.kind) {
    case SlmpErrorKind::InvalidRequest:
        return {.failure_class = FailureClass::Request, .action = RetryAction::Abandon};
    case SlmpErrorKind::NotOpen:
    case SlmpErrorKind::ConnectFailed:
        return {.failure_class = FailureClass::Connection, .action = RetryAction::Reconnect};
    case SlmpErrorKind::SendFailed:
    case SlmpErrorKind::ReceiveFailed:
    case SlmpErrorKind::ConnectionClosed:
        return {.failure_class = FailureClass::Connection, .action = unless_sent(error)};
    case SlmpErrorKind::Timeout:
        return {.failure_class = FailureClass::NoResponse, .action = RetryAction::Reconnect};
    case SlmpErrorKind::MalformedResponse:
        return {.failure_class = FailureClass::Protocol, .action = unless_sent(error)};
    case SlmpErrorKind::EndCode: {
        const bool retryable =
            error.end_code &&
            std::ranges::any_of(policy.retryable_end_codes, [&error](const EndCodeRule& rule) {
                return rule.matches(*error.end_code);
            });
        return {.failure_class = FailureClass::PlcReported,
                .action = retryable ? RetryAction::RetryNow : RetryAction::NextCycle};
    }
    }
    return {.failure_class = FailureClass::Protocol, .action = RetryAction::Reconnect};
}

RetryAction next_action(const SlmpError& error, const AttemptCount& made,
                        const RetryPolicy& policy) noexcept
{
    const auto action = classify_failure(error, policy).action;
    if (action == RetryAction::RetryNow && made.sent >= policy.max_attempts) {
        return RetryAction::NextCycle;
    }
    if (action == RetryAction::ReconnectNow && made.reconnects >= kMaxStaleReconnectsPerRead) {
        return RetryAction::Reconnect;
    }
    return action;
}

std::chrono::milliseconds worst_case_read_duration(std::chrono::milliseconds timeout,
                                                   std::chrono::milliseconds connect_timeout,
                                                   const RetryPolicy& policy) noexcept
{
    const auto attempts = std::max<std::chrono::milliseconds::rep>(policy.max_attempts, 1);
    return timeout * attempts + policy.retry_delay * (attempts - 1) +
           connect_timeout *
               static_cast<std::chrono::milliseconds::rep>(kMaxStaleReconnectsPerRead);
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

RetriedRead read_d_words_with_retry(ISlmpClient& client, std::uint32_t start,
                                    std::span<std::uint16_t> out, const RetryPolicy& policy,
                                    const RetryWait& wait, const ReopenClient& reconnect)
{
    AttemptCount made;
    const auto finish = [&made](DReadResult result, RetryAction action, bool stopped) {
        return RetriedRead{
            .result = std::move(result), .made = made, .action = action, .stopped = stopped};
    };
    while (true) {
        auto result = client.read_d_words(start, out);
        if (result.ok()) {
            ++made.sent;
            return finish(std::move(result), RetryAction::NextCycle, false);
        }
        if (result.error().request_sent) {
            ++made.sent;
        }
        auto action = next_action(result.error(), made, policy);
        if (action == RetryAction::ReconnectNow && !reconnect) {
            action = RetryAction::Reconnect;
        }
        if (action == RetryAction::RetryNow) {
            if (wait && !wait(policy.retry_delay)) {
                return finish(std::move(result), RetryAction::NextCycle, true);
            }
            continue;
        }
        if (action == RetryAction::ReconnectNow) {
            if (wait && !wait(std::chrono::milliseconds::zero())) {
                return finish(std::move(result), RetryAction::Reconnect, true);
            }
            ++made.reconnects;
            auto opened = reconnect(result.error());
            if (!opened.ok()) {
                return finish(DReadResult::failure(opened.error()), RetryAction::Reconnect, false);
            }
            continue;
        }
        return finish(std::move(result), action, false);
    }
}

} // namespace ieg::slmp
