// SLMP retry/reconnect/backoff policy: failure classification (including whether the request was
// sent), bounded repetitions, policy validation, worst-case duration, cross-cycle backoff, and the
// retrying read with a fake client and over real TCP (a PLC that closes the idle connection).
#include "ieg/slmp/retry_policy.hpp"
#include "ieg/slmp/slmp_tcp_client.hpp"
#include "slmp/fake_slmp_server.hpp"
#include "slmp/slmp_source_test_support.hpp"
#include "slmp/slmp_test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace ieg::slmp;
using namespace std::chrono_literals;
using ieg::slmp::testing::fake_error;
using ieg::slmp::testing::FakeSlmpDevice;

RetryPolicy with_end_codes(std::vector<EndCodeRule> rules)
{
    RetryPolicy policy;
    policy.retryable_end_codes = std::move(rules);
    return policy;
}

// ---- Classification ----------------------------------------------------------------------------

SLMP_TEST(SlmpRetryPolicy, ClassifiesEveryErrorKind)
{
    struct Case
    {
        SlmpError error;
        FailureClass failure_class;
        RetryAction action;
    };
    const std::vector<Case> cases{
        {fake_error(SlmpErrorKind::InvalidRequest, std::nullopt, false), FailureClass::Request,
         RetryAction::Abandon},
        {fake_error(SlmpErrorKind::NotOpen, std::nullopt, false), FailureClass::Connection,
         RetryAction::Reconnect},
        {fake_error(SlmpErrorKind::ConnectFailed, std::nullopt, false), FailureClass::Connection,
         RetryAction::Reconnect},
        // Stale connection found before anything was sent: reconnect at once.
        {fake_error(SlmpErrorKind::ConnectionClosed, std::nullopt, false), FailureClass::Connection,
         RetryAction::ReconnectNow},
        {fake_error(SlmpErrorKind::ReceiveFailed, std::nullopt, false), FailureClass::Connection,
         RetryAction::ReconnectNow},
        {fake_error(SlmpErrorKind::SendFailed, std::nullopt, false), FailureClass::Connection,
         RetryAction::ReconnectNow},
        {fake_error(SlmpErrorKind::MalformedResponse, std::nullopt, false), FailureClass::Protocol,
         RetryAction::ReconnectNow},
        // The same failures after the request was sent: end the cycle.
        {fake_error(SlmpErrorKind::ConnectionClosed), FailureClass::Connection,
         RetryAction::Reconnect},
        {fake_error(SlmpErrorKind::ReceiveFailed), FailureClass::Connection,
         RetryAction::Reconnect},
        {fake_error(SlmpErrorKind::SendFailed), FailureClass::Connection, RetryAction::Reconnect},
        {fake_error(SlmpErrorKind::MalformedResponse), FailureClass::Protocol,
         RetryAction::Reconnect},
        // A timeout is never repeated at once over TCP.
        {fake_error(SlmpErrorKind::Timeout), FailureClass::NoResponse, RetryAction::Reconnect},
        {fake_error(SlmpErrorKind::EndCode, 0xC059), FailureClass::PlcReported,
         RetryAction::NextCycle},
    };
    for (const auto& test : cases) {
        const auto decision = classify_failure(test.error, RetryPolicy{});
        if (decision.failure_class != test.failure_class || decision.action != test.action) {
            ::ieg::slmp::testing::report_failure(
                __FILE__, __LINE__,
                std::string{to_string(test.error.kind)} +
                    " sent=" + (test.error.request_sent ? "1" : "0") + ": got " +
                    std::string{to_string(decision.failure_class)} + "/" +
                    std::string{to_string(decision.action)});
        }
    }
}

SLMP_TEST(SlmpRetryPolicy, OnlyListedEndCodesAreRepeated)
{
    const auto policy =
        with_end_codes({{.mask = 0xFFFF, .value = 0xC059}, {.mask = 0xFF00, .value = 0x4000}});
    CHECK_SAME(classify_failure(fake_error(SlmpErrorKind::EndCode, 0xC059), policy).action,
               RetryAction::RetryNow);
    CHECK_SAME(classify_failure(fake_error(SlmpErrorKind::EndCode, 0x40A1), policy).action,
               RetryAction::RetryNow);
    CHECK_SAME(classify_failure(fake_error(SlmpErrorKind::EndCode, 0xC05A), policy).action,
               RetryAction::NextCycle);
    // An end-code error without a code is never repeated.
    CHECK_SAME(classify_failure(fake_error(SlmpErrorKind::EndCode), policy).action,
               RetryAction::NextCycle);
    // Nothing is listed by default.
    CHECK_SAME(classify_failure(fake_error(SlmpErrorKind::EndCode, 0xC059), RetryPolicy{}).action,
               RetryAction::NextCycle);
}

SLMP_TEST(SlmpRetryPolicy, RepetitionsAreBounded)
{
    const auto policy = with_end_codes({{.mask = 0xFFFF, .value = 0xC059}});
    const auto busy = fake_error(SlmpErrorKind::EndCode, 0xC059);
    CHECK_SAME(next_action(busy, {.sent = 1, .reconnects = 0}, policy), RetryAction::RetryNow);
    CHECK_SAME(next_action(busy, {.sent = 2, .reconnects = 0}, policy), RetryAction::NextCycle);

    const auto stale = fake_error(SlmpErrorKind::ConnectionClosed, std::nullopt, false);
    CHECK_SAME(next_action(stale, {.sent = 0, .reconnects = 0}, policy), RetryAction::ReconnectNow);
    CHECK_SAME(next_action(stale, {.sent = 0, .reconnects = 1}, policy), RetryAction::Reconnect);
    // A stale-connection reconnect does not depend on max_attempts.
    auto single = policy;
    single.max_attempts = 1;
    CHECK_SAME(next_action(stale, {.sent = 5, .reconnects = 0}, single), RetryAction::ReconnectNow);
    CHECK_SAME(next_action(busy, {.sent = 1, .reconnects = 0}, single), RetryAction::NextCycle);
}

// ---- Validation, duration, backoff -------------------------------------------------------------

SLMP_TEST(SlmpRetryPolicy, ValidatesThePolicy)
{
    const auto rejects = [](const RetryPolicy& policy) {
        try {
            validate_policy(policy);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    CHECK(!rejects(RetryPolicy{}));
    auto p = RetryPolicy{};
    p.max_attempts = 0;
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.max_attempts = 6;
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.max_attempts = 5;
    CHECK(!rejects(p));
    p = RetryPolicy{};
    p.retry_delay = -1ms;
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.retry_delay = 5001ms;
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.retry_delay = 0ms;
    CHECK(!rejects(p));
    p = with_end_codes({{.mask = 0x0000, .value = 0x0000}}); // matches everything, even success
    CHECK(rejects(p));
    p = with_end_codes({{.mask = 0xFF00, .value = 0x00FF}}); // value outside the mask
    CHECK(rejects(p));
    p = with_end_codes({{.mask = 0x00FF, .value = 0x0000}}); // matches 0x0000
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.failed_cycles_before_backoff = 0;
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.backoff_initial = 0ms;
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.backoff_max = 500ms; // below initial
    CHECK(rejects(p));
    p = RetryPolicy{};
    p.backoff_max = 3'600'001ms;
    CHECK(rejects(p));
}

SLMP_TEST(SlmpRetryPolicy, WorstCaseDurationIncludesOneReconnect)
{
    CHECK_SAME(worst_case_read_duration(1000ms, 500ms, RetryPolicy{}), 2000ms + 100ms + 500ms);
    auto single = RetryPolicy{};
    single.max_attempts = 1;
    CHECK_SAME(worst_case_read_duration(1000ms, 500ms, single), 1500ms);
}

SLMP_TEST(SlmpRetryPolicy, BackoffAfterConsecutiveFailedCycles)
{
    CHECK_SAME(next_poll_delay(1000ms, 0, RetryPolicy{}), 1000ms);
    CHECK_SAME(next_poll_delay(1000ms, 2, RetryPolicy{}), 1000ms);
    CHECK_SAME(next_poll_delay(500ms, 3, RetryPolicy{}), 1000ms);
    CHECK_SAME(next_poll_delay(500ms, 4, RetryPolicy{}), 2000ms);
    CHECK_SAME(next_poll_delay(500ms, 5, RetryPolicy{}), 4000ms);
    CHECK_SAME(next_poll_delay(500ms, 9, RetryPolicy{}), 60'000ms);    // capped
    CHECK_SAME(next_poll_delay(500ms, 4000, RetryPolicy{}), 60'000ms); // no overflow
    CHECK_SAME(next_poll_delay(5000ms, 3, RetryPolicy{}), 5000ms);     // never faster than polling
}

// ---- The retrying read -------------------------------------------------------------------------

struct ReopenLog
{
    int calls{0};
    std::vector<SlmpErrorKind> causes;
};

ReopenClient reopen_through(ISlmpClient& client, ReopenLog& log)
{
    return [&client, &log](const SlmpError& cause) {
        ++log.calls;
        log.causes.push_back(cause.kind);
        return client.open();
    };
}

SLMP_TEST(SlmpRetryPolicy, SuccessOnTheFirstAttempt)
{
    FakeSlmpDevice device;
    device.set_words(10, {7, 8});
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::uint16_t> words(2, 0);
    ReopenLog log;
    const auto read = read_d_words_with_retry(*client, 10, words, RetryPolicy{}, {},
                                              reopen_through(*client, log));
    REQUIRE(read.result.ok());
    CHECK_SAME(words, (std::vector<std::uint16_t>{7, 8}));
    CHECK_SAME(read.made, (AttemptCount{.sent = 1, .reconnects = 0}));
    CHECK_EQ(log.calls, 0);
}

SLMP_TEST(SlmpRetryPolicy, StaleConnectionIsReopenedAndTheReadRepeated)
{
    FakeSlmpDevice device;
    device.set_words(0, {42});
    device.push_idle_close();
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::uint16_t> words(1, 0);
    ReopenLog log;
    const auto read =
        read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, reopen_through(*client, log));
    REQUIRE(read.result.ok());
    CHECK_EQ(words[0], 42);
    CHECK_SAME(read.made, (AttemptCount{.sent = 1, .reconnects = 1}));
    CHECK_EQ(log.calls, 1);
    CHECK_SAME(log.causes, (std::vector<SlmpErrorKind>{SlmpErrorKind::ConnectionClosed}));
    CHECK_EQ(device.opens(), 2);
    CHECK(client->is_open());
}

SLMP_TEST(SlmpRetryPolicy, OnlyOneImmediateReconnectPerRead)
{
    FakeSlmpDevice device;
    device.push_idle_close();
    device.push_idle_close(); // closed again right after reconnecting
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::uint16_t> words(1, 0);
    ReopenLog log;
    const auto read =
        read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, reopen_through(*client, log));
    REQUIRE(!read.result.ok());
    CHECK_SAME(read.result.error().kind, SlmpErrorKind::ConnectionClosed);
    CHECK_SAME(read.action, RetryAction::Reconnect);
    CHECK_EQ(log.calls, 1);
    CHECK_EQ(device.requests().size(), 2U);
}

SLMP_TEST(SlmpRetryPolicy, FailedReconnectReturnsTheConnectError)
{
    FakeSlmpDevice device;
    device.push_idle_close();
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    device.fail_next_opens(1);
    std::vector<std::uint16_t> words(1, 0x5A5A);
    ReopenLog log;
    const auto read =
        read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, reopen_through(*client, log));
    REQUIRE(!read.result.ok());
    CHECK_SAME(read.result.error().kind, SlmpErrorKind::ConnectFailed);
    CHECK_SAME(read.action, RetryAction::Reconnect);
    CHECK_EQ(words[0], 0x5A5A);
    CHECK_EQ(device.requests().size(), 1U);
}

SLMP_TEST(SlmpRetryPolicy, WithoutReopenAStaleConnectionEndsTheRead)
{
    FakeSlmpDevice device;
    device.push_idle_close();
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::uint16_t> words(1, 0);
    const auto read = read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, {});
    CHECK_SAME(read.action, RetryAction::Reconnect);
    CHECK_EQ(device.opens(), 1);
}

SLMP_TEST(SlmpRetryPolicy, TimeoutIsNotRepeated)
{
    FakeSlmpDevice device;
    device.push_fault(fake_error(SlmpErrorKind::Timeout));
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::uint16_t> words(1, 0);
    ReopenLog log;
    const auto read =
        read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, reopen_through(*client, log));
    REQUIRE(!read.result.ok());
    CHECK_SAME(read.result.error().kind, SlmpErrorKind::Timeout);
    CHECK_SAME(read.action, RetryAction::Reconnect);
    CHECK_EQ(log.calls, 0);
    CHECK_EQ(device.requests().size(), 1U);
    CHECK(!client->is_open()); // the source reconnects at the next cycle
}

SLMP_TEST(SlmpRetryPolicy, ListedEndCodeIsRepeatedOnTheSameConnection)
{
    FakeSlmpDevice device;
    device.set_words(0, {9});
    device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC059));
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::chrono::milliseconds> waits;
    const RetryWait wait = [&waits](std::chrono::milliseconds delay) {
        waits.push_back(delay);
        return true;
    };
    std::vector<std::uint16_t> words(1, 0);
    const auto policy = with_end_codes({{.mask = 0xFFFF, .value = 0xC059}});
    const auto read = read_d_words_with_retry(*client, 0, words, policy, wait, {});
    REQUIRE(read.result.ok());
    CHECK_EQ(words[0], 9);
    CHECK_SAME(read.made, (AttemptCount{.sent = 2, .reconnects = 0}));
    CHECK_SAME(waits, (std::vector<std::chrono::milliseconds>{100ms}));
    CHECK_EQ(device.opens(), 1);

    // Exhausted after max_attempts: reported, connection kept.
    device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC059));
    device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC059));
    const auto exhausted = read_d_words_with_retry(*client, 0, words, policy, wait, {});
    REQUIRE(!exhausted.result.ok());
    CHECK_SAME(exhausted.action, RetryAction::NextCycle);
    CHECK_EQ(exhausted.made.sent, 2U);
    CHECK(client->is_open());
}

SLMP_TEST(SlmpRetryPolicy, UnlistedEndCodeAndInvalidRequestAreNotRepeated)
{
    FakeSlmpDevice device;
    device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC051));
    device.push_fault(fake_error(SlmpErrorKind::InvalidRequest, std::nullopt, false));
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    std::vector<std::uint16_t> words(1, 0);
    const auto end_code = read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, {});
    CHECK_SAME(end_code.action, RetryAction::NextCycle);
    const auto invalid = read_d_words_with_retry(*client, 0, words, RetryPolicy{}, {}, {});
    CHECK_SAME(invalid.action, RetryAction::Abandon);
    CHECK_EQ(device.requests().size(), 2U);
}

SLMP_TEST(SlmpRetryPolicy, StopDuringTheWaitEndsTheRead)
{
    FakeSlmpDevice device;
    device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC059));
    device.push_idle_close();
    auto client = device.make_client();
    REQUIRE(client->open().ok());
    const RetryWait stopping = [](std::chrono::milliseconds) { return false; };
    std::vector<std::uint16_t> words(1, 0);
    const auto policy = with_end_codes({{.mask = 0xFFFF, .value = 0xC059}});
    const auto retry = read_d_words_with_retry(*client, 0, words, policy, stopping, {});
    CHECK(retry.stopped);
    ReopenLog log;
    const auto reconnect =
        read_d_words_with_retry(*client, 0, words, policy, stopping, reopen_through(*client, log));
    CHECK(reconnect.stopped);
    CHECK_EQ(log.calls, 0); // no connect attempt once stopping
    CHECK_EQ(device.requests().size(), 2U);
}

// ---- Over real TCP: a PLC that closes idle connections -----------------------------------------

SLMP_TEST(SlmpRetryPolicy, IdleCloseByARealPeerCostsNoData)
{
    using ieg::slmp::testing::Bytes;
    using ieg::slmp::testing::ServerAction;
    // Answers every request, then closes the connection (an aggressive idle timeout).
    const ieg::slmp::testing::FakeSlmpServer server([](const Bytes& request) {
        return std::vector<ServerAction>{
            {.bytes = ieg::slmp::testing::make_response(request, 0x0000,
                                                        ieg::slmp::testing::word_bytes({0x0102})),
             .delay = 0ms,
             .close_after = true}};
    });
    SlmpTcpClientOptions options;
    options.host = "127.0.0.1";
    options.port = server.port();
    SlmpTcpClient client(options);
    REQUIRE(client.open().ok());
    ReopenLog log;
    std::vector<std::uint16_t> words(1, 0);
    for (int cycle = 0; cycle < 3; ++cycle) {
        REQUIRE(server.wait_handled(static_cast<std::size_t>(cycle), 1s));
        std::this_thread::sleep_for(20ms); // the close reaches the client
        const auto read = read_d_words_with_retry(client, 0, words, RetryPolicy{}, {},
                                                  reopen_through(client, log));
        REQUIRE(read.result.ok());
        CHECK_EQ(words[0], 0x0102);
    }
    CHECK_EQ(log.calls, 2); // before the second and the third read
    CHECK_EQ(server.connections(), 3U);
}

SLMP_TEST(SlmpRetryPolicy, NamesAreStable)
{
    CHECK_SAME(to_string(FailureClass::Request), std::string_view{"request"});
    CHECK_SAME(to_string(FailureClass::Connection), std::string_view{"connection"});
    CHECK_SAME(to_string(FailureClass::NoResponse), std::string_view{"no_response"});
    CHECK_SAME(to_string(FailureClass::Protocol), std::string_view{"protocol"});
    CHECK_SAME(to_string(FailureClass::PlcReported), std::string_view{"plc_reported"});
    CHECK_SAME(to_string(RetryAction::RetryNow), std::string_view{"retry_now"});
    CHECK_SAME(to_string(RetryAction::ReconnectNow), std::string_view{"reconnect_now"});
    CHECK_SAME(to_string(RetryAction::NextCycle), std::string_view{"next_cycle"});
    CHECK_SAME(to_string(RetryAction::Reconnect), std::string_view{"reconnect"});
    CHECK_SAME(to_string(RetryAction::Abandon), std::string_view{"abandon"});
}

} // namespace

SLMP_TEST_MAIN()
