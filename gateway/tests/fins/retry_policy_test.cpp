// Retry/backoff policy: failure classification, end-code rules, attempt bounds, cross-cycle
// backoff and the retrying read (scripted client, plus one real-UDP case).

#include "fins/fake_fins_peer.hpp"
#include "fins/fins_test_harness.hpp"
#include "fins/scripted_fins_client.hpp"
#include "ieg/fins/fins_udp_client.hpp"
#include "ieg/fins/retry_policy.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace {

using namespace ieg::fins;
using namespace std::chrono_literals;
using ieg::fins::testing::ScriptedFinsClient;

FinsError error(FinsErrorKind kind, std::optional<std::uint16_t> end_code = std::nullopt)
{
    return FinsError{
        .kind = kind, .end_code = end_code, .system_errno = std::nullopt, .detail = "test"};
}

FailureDecision decision(FailureClass failure_class, RetryAction action)
{
    return FailureDecision{.failure_class = failure_class, .action = action};
}

bool rejects(const RetryPolicy& policy)
{
    try {
        validate_policy(policy);
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

// Records every requested pause and answers `allow`.
struct RecordingWait
{
    std::vector<std::chrono::milliseconds> pauses;
    bool allow{true};

    RetryWait function()
    {
        return [this](std::chrono::milliseconds pause) {
            pauses.push_back(pause);
            return allow;
        };
    }
};

// ---- Classification
// -------------------------------------------------------------------------------

FINS_TEST(RetryPolicy, ClassifiesEveryErrorKind)
{
    const RetryPolicy policy{};
    using enum FinsErrorKind;
    using enum FailureClass;
    using enum RetryAction;
    CHECK_SAME(classify_failure(error(InvalidRequest), policy), decision(Request, Abandon));
    CHECK_SAME(classify_failure(error(NotOpen), policy), decision(Socket, Reopen));
    CHECK_SAME(classify_failure(error(SocketError), policy), decision(Socket, Reopen));
    CHECK_SAME(classify_failure(error(ReceiveFailed), policy), decision(Socket, Reopen));
    CHECK_SAME(classify_failure(error(SendFailed), policy), decision(Transport, NextCycle));
    CHECK_SAME(classify_failure(error(Timeout), policy), decision(NoResponse, RetryNow));
    CHECK_SAME(classify_failure(error(MalformedResponse), policy), decision(Protocol, NextCycle));
    CHECK_SAME(classify_failure(error(EndCode, 0x1234), policy), decision(PlcReported, NextCycle));
}

FINS_TEST(RetryPolicy, NoEndCodeIsRetriedImmediatelyByDefault)
{
    const RetryPolicy policy{};
    // Including codes whose low byte carries bits that vendor docs may call warning flags:
    // every nonzero code is a failed read and is left to the next cycle.
    constexpr std::array<std::uint16_t, 10> codes{0x0001, 0x0040, 0x0080, 0x00C0, 0x0101,
                                                  0x0205, 0x1103, 0x2201, 0x8000, 0xFFFF};
    for (const auto code : codes) {
        CHECK_SAME(next_action(error(FinsErrorKind::EndCode, code), 1, policy),
                   RetryAction::NextCycle);
    }
}

FINS_TEST(RetryPolicy, OperatorEndCodeRulesMatchExactCodesOrMasks)
{
    RetryPolicy policy{};
    policy.retryable_end_codes = {EndCodeRule{.mask = 0xFFFF, .value = 0x1234},
                                  EndCodeRule{.mask = 0xFF00, .value = 0x0200}};
    validate_policy(policy);
    const auto action = [&policy](std::uint16_t code) {
        return classify_failure(error(FinsErrorKind::EndCode, code), policy).action;
    };
    CHECK_SAME(action(0x1234), RetryAction::RetryNow);
    CHECK_SAME(action(0x1235), RetryAction::NextCycle);
    CHECK_SAME(action(0x0201), RetryAction::RetryNow);
    CHECK_SAME(action(0x02FF), RetryAction::RetryNow);
    CHECK_SAME(action(0x0301), RetryAction::NextCycle);
    // An EndCode error without a code (not produced by the client) never matches a rule.
    CHECK_SAME(classify_failure(error(FinsErrorKind::EndCode), policy).action,
               RetryAction::NextCycle);
}

FINS_TEST(RetryPolicy, AttemptsAreBounded)
{
    RetryPolicy policy{};
    policy.max_attempts = 3;
    const auto timeout = error(FinsErrorKind::Timeout);
    CHECK_SAME(next_action(timeout, 1, policy), RetryAction::RetryNow);
    CHECK_SAME(next_action(timeout, 2, policy), RetryAction::RetryNow);
    CHECK_SAME(next_action(timeout, 3, policy), RetryAction::NextCycle);
    policy.max_attempts = 1;
    CHECK_SAME(next_action(timeout, 1, policy), RetryAction::NextCycle);
    // Non-retryable actions are unaffected by the attempt count.
    CHECK_SAME(next_action(error(FinsErrorKind::SocketError), 1, policy), RetryAction::Reopen);
    CHECK_SAME(next_action(error(FinsErrorKind::InvalidRequest), 1, policy), RetryAction::Abandon);
}

// ---- Validation and timing
// --------------------------------------------------------------------------

FINS_TEST(RetryPolicy, ValidatesPolicies)
{
    const RetryPolicy base{};
    CHECK(!rejects(base));
    auto p = base;
    p.max_attempts = 0;
    CHECK(rejects(p));
    p = base;
    p.max_attempts = kMaxAttemptsLimit + 1;
    CHECK(rejects(p));
    p = base;
    p.max_attempts = kMaxAttemptsLimit;
    p.retry_delay = 0ms;
    CHECK(!rejects(p));
    p = base;
    p.retry_delay = -1ms;
    CHECK(rejects(p));
    p = base;
    p.retry_delay = kMaxRetryDelay + 1ms;
    CHECK(rejects(p));
    p = base;
    p.retryable_end_codes = {EndCodeRule{.mask = 0x0000, .value = 0x0000}}; // matches everything
    CHECK(rejects(p));
    p = base;
    p.retryable_end_codes = {EndCodeRule{.mask = 0xFF00, .value = 0x0201}}; // value outside mask
    CHECK(rejects(p));
    p = base;
    p.retryable_end_codes = {EndCodeRule{.mask = 0xFF00, .value = 0x0000}}; // would match 0x0000
    CHECK(rejects(p));
    p = base;
    p.failed_cycles_before_backoff = 0;
    CHECK(rejects(p));
    p = base;
    p.backoff_initial = 0ms;
    CHECK(rejects(p));
    p = base;
    p.backoff_max = p.backoff_initial - 1ms;
    CHECK(rejects(p));
    p = base;
    p.backoff_max = 3'600'001ms;
    CHECK(rejects(p));
}

FINS_TEST(RetryPolicy, WorstCaseReadDuration)
{
    RetryPolicy policy{}; // 2 attempts, 100 ms delay
    CHECK_SAME(worst_case_read_duration(1000ms, policy), 2100ms);
    policy.max_attempts = 1;
    CHECK_SAME(worst_case_read_duration(1000ms, policy), 1000ms);
    policy.max_attempts = 5;
    policy.retry_delay = 0ms;
    CHECK_SAME(worst_case_read_duration(200ms, policy), 1000ms);
}

FINS_TEST(RetryPolicy, PollDelayBacksOffAfterConsecutiveFailedCycles)
{
    RetryPolicy policy{};
    policy.failed_cycles_before_backoff = 3;
    policy.backoff_initial = 1000ms;
    policy.backoff_max = 8000ms;
    const auto delay = [&policy](std::chrono::milliseconds interval, unsigned failures) {
        return next_poll_delay(interval, failures, policy);
    };
    CHECK_SAME(delay(500ms, 0), 500ms);
    CHECK_SAME(delay(500ms, 2), 500ms);
    CHECK_SAME(delay(500ms, 3), 1000ms);
    CHECK_SAME(delay(500ms, 4), 2000ms);
    CHECK_SAME(delay(500ms, 5), 4000ms);
    CHECK_SAME(delay(500ms, 6), 8000ms);
    CHECK_SAME(delay(500ms, 60), 8000ms);             // capped
    CHECK_SAME(delay(500ms, 4'000'000'000U), 8000ms); // no overflow
    CHECK_SAME(delay(20'000ms, 6), 20'000ms);         // never faster than the poll interval
}

// ---- Retrying read (scripted client)
// --------------------------------------------------------------

FINS_TEST(RetryPolicy, SuccessNeedsNoRetry)
{
    ScriptedFinsClient client;
    client.push_success({0x0102, 0x0304});
    RecordingWait wait;
    std::vector<std::uint16_t> out(2, 0);
    const auto read = read_dm_words_with_retry(client, 100, out, RetryPolicy{}, wait.function());
    REQUIRE(read.result.ok());
    CHECK_EQ(read.attempts, 1U);
    CHECK(!read.stopped);
    CHECK(wait.pauses.empty());
    CHECK_SAME(out, (std::vector<std::uint16_t>{0x0102, 0x0304}));
}

FINS_TEST(RetryPolicy, TimeoutIsRetriedOnceAfterTheDelay)
{
    ScriptedFinsClient client;
    client.push_failure(FinsErrorKind::Timeout);
    client.push_success({0x0007});
    RecordingWait wait;
    std::vector<std::uint16_t> out(1, 0);
    const auto read = read_dm_words_with_retry(client, 5, out, RetryPolicy{}, wait.function());
    REQUIRE(read.result.ok());
    CHECK_EQ(read.attempts, 2U);
    CHECK_SAME(wait.pauses, std::vector<std::chrono::milliseconds>{100ms});
    CHECK_EQ(out[0], 7);
    CHECK_EQ(client.calls().size(), 2U);
}

FINS_TEST(RetryPolicy, RepeatedTimeoutsStopAtMaxAttempts)
{
    ScriptedFinsClient client;
    for (int i = 0; i < 5; ++i) {
        client.push_failure(FinsErrorKind::Timeout);
    }
    RetryPolicy policy{};
    policy.max_attempts = 3;
    RecordingWait wait;
    std::vector<std::uint16_t> out(1, 0x5A5A);
    const auto read = read_dm_words_with_retry(client, 0, out, policy, wait.function());
    REQUIRE(!read.result.ok());
    CHECK_SAME(read.result.error().kind, FinsErrorKind::Timeout);
    CHECK_EQ(read.attempts, 3U);
    CHECK_SAME(read.action, RetryAction::NextCycle);
    CHECK_EQ(wait.pauses.size(), 2U);
    CHECK_EQ(out[0], 0x5A5A);
}

FINS_TEST(RetryPolicy, EndCodeIsNotRetriedUnlessConfigured)
{
    ScriptedFinsClient client;
    client.push_failure(FinsErrorKind::EndCode, 0x0040);
    client.push_success({1});
    RecordingWait wait;
    std::vector<std::uint16_t> out(1, 0);
    auto read = read_dm_words_with_retry(client, 0, out, RetryPolicy{}, wait.function());
    REQUIRE(!read.result.ok());
    CHECK_SAME(read.result.error().end_code, std::optional<std::uint16_t>{0x0040}); // kept raw
    CHECK_EQ(read.attempts, 1U);
    CHECK_SAME(read.action, RetryAction::NextCycle);
    CHECK_EQ(out[0], 0);

    ScriptedFinsClient configured;
    configured.push_failure(FinsErrorKind::EndCode, 0x1234);
    configured.push_success({9});
    RetryPolicy policy{};
    policy.retryable_end_codes = {EndCodeRule{.mask = 0xFFFF, .value = 0x1234}};
    read = read_dm_words_with_retry(configured, 0, out, policy, wait.function());
    REQUIRE(read.result.ok());
    CHECK_EQ(read.attempts, 2U);
    CHECK_EQ(out[0], 9);
}

FINS_TEST(RetryPolicy, NonRetryableFailuresReturnTheirAction)
{
    const auto run = [](FinsErrorKind kind) {
        ScriptedFinsClient client;
        client.push_failure(kind);
        client.push_success({1});
        std::vector<std::uint16_t> out(1, 0);
        const auto read = read_dm_words_with_retry(client, 0, out, RetryPolicy{}, RetryWait{});
        CHECK_EQ(read.attempts, 1U);
        return read.action;
    };
    CHECK_SAME(run(FinsErrorKind::InvalidRequest), RetryAction::Abandon);
    CHECK_SAME(run(FinsErrorKind::SocketError), RetryAction::Reopen);
    CHECK_SAME(run(FinsErrorKind::NotOpen), RetryAction::Reopen);
    CHECK_SAME(run(FinsErrorKind::SendFailed), RetryAction::NextCycle);
    CHECK_SAME(run(FinsErrorKind::MalformedResponse), RetryAction::NextCycle);
}

FINS_TEST(RetryPolicy, StopDuringTheRetryPauseEndsTheRead)
{
    ScriptedFinsClient client;
    client.push_failure(FinsErrorKind::Timeout);
    client.push_success({1});
    RecordingWait wait;
    wait.allow = false;
    std::vector<std::uint16_t> out(1, 0);
    const auto read = read_dm_words_with_retry(client, 0, out, RetryPolicy{}, wait.function());
    REQUIRE(!read.result.ok());
    CHECK(read.stopped);
    CHECK_EQ(read.attempts, 1U);
    CHECK_EQ(client.calls().size(), 1U);
}

// ---- Retrying read over real UDP ----------------------------------------------------------------

FINS_TEST(RetryPolicy, LostRequestIsRecoveredWithANewSid)
{
    using ieg::fins::testing::Bytes;
    using ieg::fins::testing::make_response;
    using ieg::fins::testing::PeerReply;
    int call = 0;
    const ieg::fins::testing::FakeFinsPeer peer([&call](const Bytes& request) {
        ++call;
        if (call == 1) {
            return std::vector<PeerReply>{}; // first request "lost"
        }
        return std::vector<PeerReply>{{.bytes = make_response(request, 0x0000, {0x00, 0x2A})}};
    });
    FinsUdpClient client(
        FinsUdpClientOptions{.host = "127.0.0.1",
                             .port = peer.port(),
                             .local_port = 0,
                             .route = {.plc = {.network = 0, .node = 10, .unit = 0},
                                       .gateway = {.network = 0, .node = 20, .unit = 0},
                                       .gateway_count = 2},
                             .timeout = 100ms,
                             .limits = {},
                             .first_sid = 1});
    REQUIRE(client.open().ok());
    RecordingWait wait;
    std::vector<std::uint16_t> out(1, 0);
    const auto read = read_dm_words_with_retry(client, 29'001, out, RetryPolicy{}, wait.function());
    REQUIRE(read.result.ok());
    CHECK_EQ(read.attempts, 2U);
    CHECK_EQ(read.result.value().sid, 2);
    CHECK_EQ(out[0], 0x2A);
    const auto requests = peer.requests();
    REQUIRE(requests.size() == 2);
    CHECK_EQ(requests[0].at(9), 1);
    CHECK_EQ(requests[1].at(9), 2);
    CHECK_EQ(client.stats().timeouts, 1U);
}

} // namespace

FINS_TEST_MAIN()
