// FinsUdpClient against an in-process fake PLC on 127.0.0.1 (real UDP sockets, no simulator
// process): request bytes, response correlation, malformed responses and timeouts.

#include "fins/fake_fins_peer.hpp"
#include "fins/fins_test_harness.hpp"
#include "ieg/fins/fins_udp_client.hpp"

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace ieg::fins;
using namespace std::chrono_literals;
using ieg::fins::testing::Bytes;
using ieg::fins::testing::FakeFinsPeer;
using ieg::fins::testing::make_response;
using ieg::fins::testing::PeerReply;
using ieg::fins::testing::word_bytes;

using Clock = std::chrono::steady_clock;

constexpr FinsRoute kRoute{.plc = {.network = 0, .node = 0x0A, .unit = 0},
                           .gateway = {.network = 0, .node = 0x14, .unit = 0},
                           .gateway_count = 0x02};

FinsUdpClientOptions options_for(const FakeFinsPeer& peer,
                                 std::chrono::milliseconds timeout = 1000ms)
{
    return FinsUdpClientOptions{.host = "127.0.0.1",
                                .port = peer.port(),
                                .local_port = 0,
                                .route = kRoute,
                                .timeout = timeout,
                                .limits = {},
                                .first_sid = 0x01};
}

// Reads DM words 0x1234, 0xABCD, ... : answers with as many words as requested.
std::vector<PeerReply> answer_counting(const Bytes& request)
{
    const auto count = static_cast<std::size_t>((request[16] << 8U) | request[17]);
    std::vector<std::uint16_t> words;
    for (std::size_t i = 0; i < count; ++i) {
        words.push_back(static_cast<std::uint16_t>(0x1000U + i));
    }
    return {PeerReply{.bytes = make_response(request, 0x0000, word_bytes(words))}};
}

std::uint8_t sid_of(const Bytes& request)
{
    return request.at(9);
}

// Opens `client` or aborts the test.
void open_or_fail(FinsUdpClient& client)
{
    const auto opened = client.open();
    REQUIRE(opened.ok());
    REQUIRE(client.is_open());
}

// ---- Success path ----------------------------------------------------------------------------

FINS_TEST(FinsUdpClient, ReadsFixtureAAndSendsTheExactRequest)
{
    const FakeFinsPeer peer([](const Bytes& request) {
        return std::vector<PeerReply>{
            {.bytes = make_response(request, 0x0000, {0x12, 0x34, 0xAB, 0xCD})}};
    });
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);

    std::vector<std::uint16_t> words(2, 0);
    const auto result = client.read_dm_words(29001, words);
    REQUIRE(result.ok());
    CHECK_SAME(words, (std::vector<std::uint16_t>{0x1234, 0xABCD}));
    CHECK_EQ(result.value().sid, 0x01);
    CHECK_EQ(result.value().start, 29001);
    CHECK_EQ(result.value().count, 2);
    CHECK_EQ(result.value().discarded_datagrams, 0U);

    const auto requests = peer.requests();
    REQUIRE(requests.size() == 1);
    CHECK_SAME(requests[0], (Bytes{0x80, 0x00, 0x02, 0x00, 0x0A, 0x00, 0x00, 0x14, 0x00, 0x01, 0x01,
                                   0x01, 0x82, 0x71, 0x49, 0x00, 0x00, 0x02}));
    CHECK_EQ(client.stats().requests_sent, 1U);
    CHECK_EQ(client.stats().responses_accepted, 1U);
}

FINS_TEST(FinsUdpClient, EverySentRequestUsesANewSidAndWrapsSkippingZero)
{
    const FakeFinsPeer peer(answer_counting);
    auto options = options_for(peer);
    options.first_sid = 0xFE;
    FinsUdpClient client(options);
    open_or_fail(client);

    std::vector<std::uint16_t> words(3, 0);
    for (int i = 0; i < 4; ++i) {
        const auto result = client.read_dm_words(100, words);
        REQUIRE(result.ok());
        CHECK_SAME(words, (std::vector<std::uint16_t>{0x1000, 0x1001, 0x1002}));
    }
    std::vector<std::uint8_t> sids;
    for (const auto& request : peer.requests()) {
        sids.push_back(sid_of(request));
    }
    CHECK_SAME(sids, (std::vector<std::uint8_t>{0xFE, 0xFF, 0x01, 0x02}));
    CHECK_EQ(client.next_sid(), 0x03);
}

FINS_TEST(FinsUdpClient, ReadsTheMaximumConfiguredBlock)
{
    const FakeFinsPeer peer(answer_counting);
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);
    std::vector<std::uint16_t> words(kMaxDmWordsPerRead, 0);
    const auto result = client.read_dm_words(0, words);
    REQUIRE(result.ok());
    CHECK_EQ(words.front(), 0x1000);
    CHECK_EQ(words.back(), static_cast<std::uint16_t>(0x1000 + kMaxDmWordsPerRead - 1));
}

FINS_TEST(FinsUdpClient, BindsTheConfiguredLocalPort)
{
    // Reserve a free port, release it and let the client bind it (tiny race accepted in tests).
    const int probe = ieg::fins::testing::open_loopback_udp();
    const auto free_port = ieg::fins::testing::local_port_of(probe);
    ::close(probe);

    const FakeFinsPeer peer(answer_counting);
    auto options = options_for(peer);
    options.local_port = free_port;
    FinsUdpClient client(options);
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    REQUIRE(client.read_dm_words(0, words).ok());
    CHECK_SAME(peer.request_source_ports(), std::vector<std::uint16_t>{free_port});
}

// ---- Timeout ---------------------------------------------------------------------------------

FINS_TEST(FinsUdpClient, SilentPeerTimesOutWithoutFabricatingData)
{
    const FakeFinsPeer peer([](const Bytes&) { return std::vector<PeerReply>{}; });
    FinsUdpClient client(options_for(peer, 150ms));
    open_or_fail(client);

    std::vector<std::uint16_t> words(2, 0x5A5A);
    const auto begin = Clock::now();
    const auto result = client.read_dm_words(0, words);
    const auto elapsed = Clock::now() - begin;

    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, FinsErrorKind::Timeout);
    CHECK_SAME(diagnostic(result.error()), std::string{"timeout"});
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 2s);
    CHECK_SAME(words, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
    CHECK_EQ(client.stats().timeouts, 1U);
}

FINS_TEST(FinsUdpClient, ForeignDatagramsDoNotExtendTheDeadline)
{
    // A stream of wrong-SID replies, one every 40 ms for 600 ms, must not keep the request alive.
    const FakeFinsPeer peer([](const Bytes& request) {
        std::vector<PeerReply> replies;
        for (int i = 0; i < 15; ++i) {
            auto wrong = make_response(request, 0x0000, {0x00, 0x01});
            wrong[9] = static_cast<std::uint8_t>(request[9] + 1U);
            replies.push_back({.bytes = wrong, .delay = 40ms});
        }
        return replies;
    });
    FinsUdpClient client(options_for(peer, 200ms));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    const auto begin = Clock::now();
    const auto result = client.read_dm_words(0, words);
    const auto elapsed = Clock::now() - begin;
    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, FinsErrorKind::Timeout);
    CHECK(elapsed < 500ms);
    CHECK(result.error().detail.find("sid_mismatch") != std::string::npos);
}

// ---- Correlation -----------------------------------------------------------------------------

FINS_TEST(FinsUdpClient, WrongSidIsDiscardedAndTheMatchingResponseAccepted)
{
    const FakeFinsPeer peer([](const Bytes& request) {
        auto wrong = make_response(request, 0x0000, {0xDE, 0xAD});
        wrong[9] = static_cast<std::uint8_t>(request[9] + 1U);
        return std::vector<PeerReply>{{.bytes = wrong},
                                      {.bytes = make_response(request, 0x0000, {0x00, 0x07})}};
    });
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    const auto result = client.read_dm_words(5, words);
    REQUIRE(result.ok());
    CHECK_EQ(words[0], 0x0007);
    CHECK_EQ(result.value().discarded_datagrams, 1U);
    CHECK_EQ(client.stats().discarded_datagrams, 1U);
}

FINS_TEST(FinsUdpClient, ResponseFromAnotherEndpointIsIgnored)
{
    const FakeFinsPeer peer([](const Bytes& request) {
        // A perfectly formed response, but sent from a different UDP port.
        return std::vector<PeerReply>{
            {.bytes = make_response(request, 0x0000, {0xDE, 0xAD}), .from_other_socket = true},
            {.bytes = make_response(request, 0x0000, {0x00, 0x2A})}};
    });
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    const auto result = client.read_dm_words(5, words);
    REQUIRE(result.ok());
    CHECK_EQ(words[0], 0x002A);
    CHECK_EQ(result.value().discarded_datagrams, 1U);
}

FINS_TEST(FinsUdpClient, OnlyWrongSenderResponsesEndInTimeout)
{
    const FakeFinsPeer peer([](const Bytes& request) {
        return std::vector<PeerReply>{
            {.bytes = make_response(request, 0x0000, {0x00, 0x01}), .from_other_socket = true}};
    });
    FinsUdpClient client(options_for(peer, 150ms));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    const auto result = client.read_dm_words(0, words);
    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, FinsErrorKind::Timeout);
    CHECK(result.error().detail.find("unexpected_sender") != std::string::npos);
}

FINS_TEST(FinsUdpClient, RouteCommandAndEchoMismatchesAreDiscarded)
{
    const FakeFinsPeer peer([](const Bytes& request) {
        auto wrong_route = make_response(request, 0x0000, {0x00, 0x01});
        wrong_route[7] = 0x0B; // SA1: another PLC node
        auto wrong_command = make_response(request, 0x0000, {0x00, 0x01});
        wrong_command[11] = 0x02; // 01 02 echo
        return std::vector<PeerReply>{{.bytes = wrong_route},
                                      {.bytes = wrong_command},
                                      {.bytes = request}, // our own request reflected back
                                      {.bytes = make_response(request, 0x0000, {0x00, 0x63})}};
    });
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    const auto result = client.read_dm_words(0, words);
    REQUIRE(result.ok());
    CHECK_EQ(words[0], 0x0063);
    CHECK_EQ(result.value().discarded_datagrams, 3U);
}

FINS_TEST(FinsUdpClient, LateResponseQueuedBeforeTheNextRequestIsDrained)
{
    int call = 0;
    const FakeFinsPeer peer([&call](const Bytes& request) {
        ++call;
        if (call == 1) { // answered only after the client's 100 ms timeout
            return std::vector<PeerReply>{
                {.bytes = make_response(request, 0x0000, {0xBA, 0xD0}), .delay = 200ms}};
        }
        return std::vector<PeerReply>{{.bytes = make_response(request, 0x0000, {0x60, 0x0D})}};
    });
    FinsUdpClient client(options_for(peer, 100ms));
    open_or_fail(client);

    std::vector<std::uint16_t> words(1, 0);
    const auto first = client.read_dm_words(0, words);
    REQUIRE(!first.ok());
    CHECK_SAME(first.error().kind, FinsErrorKind::Timeout);
    REQUIRE(peer.wait_handled(1, 2s)); // the late SID 1 answer is now queued at the client

    const auto second = client.read_dm_words(0, words);
    REQUIRE(second.ok());
    CHECK_EQ(second.value().sid, 0x02);
    CHECK_EQ(words[0], 0x600D);
    CHECK_EQ(client.stats().drained_datagrams, 1U);
    CHECK_EQ(client.stats().responses_accepted, 1U);
}

FINS_TEST(FinsUdpClient, LateResponseArrivingDuringTheNextRequestIsDiscarded)
{
    Bytes first_request;
    const FakeFinsPeer peer([&first_request](const Bytes& request) {
        if (first_request.empty()) {
            first_request = request; // silent: the client times out
            return std::vector<PeerReply>{};
        }
        // The old answer (SID 1) arrives while the client waits for SID 2, then the real one.
        return std::vector<PeerReply>{
            {.bytes = make_response(first_request, 0x0000, {0xBA, 0xD0})},
            {.bytes = make_response(request, 0x0000, {0x60, 0x0D}), .delay = 20ms}};
    });
    FinsUdpClient client(options_for(peer, 100ms));
    open_or_fail(client);

    std::vector<std::uint16_t> words(1, 0);
    REQUIRE(!client.read_dm_words(0, words).ok());
    const auto second = client.read_dm_words(0, words);
    REQUIRE(second.ok());
    CHECK_EQ(words[0], 0x600D);
    CHECK_EQ(second.value().discarded_datagrams, 1U);
    CHECK_EQ(client.stats().drained_datagrams, 0U);
}

FINS_TEST(FinsUdpClient, DuplicateResponseDoesNotCompleteALaterRequest)
{
    int call = 0;
    const FakeFinsPeer peer([&call](const Bytes& request) {
        ++call;
        const auto value = static_cast<std::uint8_t>(call);
        const auto reply = make_response(request, 0x0000, {0x00, value});
        if (call == 1) {
            return std::vector<PeerReply>{{.bytes = reply}, {.bytes = reply}}; // duplicated
        }
        // The second answer comes late, so a queued duplicate would be seen first.
        return std::vector<PeerReply>{{.bytes = reply, .delay = 50ms}};
    });
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);

    std::vector<std::uint16_t> words(1, 0);
    REQUIRE(client.read_dm_words(0, words).ok());
    CHECK_EQ(words[0], 1);
    REQUIRE(peer.wait_handled(1, 1s)); // both copies are on the wire
    const auto second = client.read_dm_words(0, words);
    REQUIRE(second.ok());
    CHECK_EQ(words[0], 2);
    CHECK_EQ(second.value().sid, 0x02);
    CHECK_EQ(client.stats().drained_datagrams + client.stats().discarded_datagrams, 1U);
}

// ---- Attributable failures ---------------------------------------------------------------------

FINS_TEST(FinsUdpClient, NonZeroEndCodeIsReportedRaw)
{
    const FakeFinsPeer peer([](const Bytes& request) {
        return std::vector<PeerReply>{{.bytes = make_response(request, 0x1234, {})}};
    });
    FinsUdpClient client(options_for(peer));
    open_or_fail(client);
    std::vector<std::uint16_t> words(2, 0x5A5A);
    const auto result = client.read_dm_words(0, words);
    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, FinsErrorKind::EndCode);
    CHECK_SAME(result.error().end_code, std::optional<std::uint16_t>{0x1234});
    CHECK_SAME(diagnostic(result.error()), std::string{"fins_end_code_0x1234"});
    CHECK_SAME(words, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
    CHECK_EQ(client.stats().end_code_errors, 1U);
}

FINS_TEST(FinsUdpClient, TruncatedOrWrongLengthResponsesAreMalformed)
{
    struct Case
    {
        const char* name;
        std::function<Bytes(const Bytes&)> build;
    };
    const std::vector<Case> cases{
        {"13 bytes",
         [](const Bytes& request) {
             auto bytes = make_response(request, 0x0000, {});
             bytes.pop_back();
             return bytes;
         }},
        {"one word for count 2",
         [](const Bytes& request) { return make_response(request, 0x0000, {0x12, 0x34}); }},
        {"trailing byte",
         [](const Bytes& request) {
             return make_response(request, 0x0000, {0x12, 0x34, 0xAB, 0xCD, 0x00});
         }},
    };
    for (const auto& test : cases) {
        const FakeFinsPeer peer([&test](const Bytes& request) {
            return std::vector<PeerReply>{{.bytes = test.build(request)}};
        });
        FinsUdpClient client(options_for(peer));
        open_or_fail(client);
        std::vector<std::uint16_t> words(2, 0x5A5A);
        const auto result = client.read_dm_words(0, words);
        if (result.ok() || result.error().kind != FinsErrorKind::MalformedResponse) {
            ::ieg::fins::testing::report_failure(__FILE__, __LINE__,
                                                 std::string{test.name} + ": not malformed");
        }
        CHECK_SAME(words, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
        CHECK_EQ(client.stats().malformed_responses, 1U);
    }
}

// ---- Rejected before any I/O --------------------------------------------------------------------

FINS_TEST(FinsUdpClient, InvalidRequestsAreRejectedBeforeSending)
{
    const FakeFinsPeer peer(answer_counting);
    auto options = options_for(peer);
    options.limits = {.max_words_per_read = 10, .dm_area_words = 32'768};
    FinsUdpClient client(options);
    open_or_fail(client);

    std::vector<std::uint16_t> none;
    std::vector<std::uint16_t> eleven(11, 0);
    std::vector<std::uint16_t> two(2, 0);
    std::vector<std::uint16_t> too_many(kMaxDmWordsPerRead + 1U, 0);
    const auto kind = [](const DmReadResult& result) {
        return result.ok() ? std::optional<FinsErrorKind>{} : std::optional{result.error().kind};
    };
    const std::optional invalid{FinsErrorKind::InvalidRequest};
    CHECK_SAME(kind(client.read_dm_words(0, none)), invalid);     // zero count
    CHECK_SAME(kind(client.read_dm_words(0, eleven)), invalid);   // above configured limit
    CHECK_SAME(kind(client.read_dm_words(0, too_many)), invalid); // above the hard cap
    CHECK_SAME(kind(client.read_dm_words(32'767, two)), invalid); // beyond DM area
    CHECK_SAME(kind(client.read_dm_words(0xFFFF, two)), invalid); // 16-bit overflow

    std::this_thread::sleep_for(50ms);
    CHECK(peer.requests().empty());
    CHECK_EQ(client.stats().requests_sent, 0U);
    CHECK_EQ(client.next_sid(), 0x01); // no SID consumed
}

FINS_TEST(FinsUdpClient, ReadWithoutOpenFailsAndCloseIsIdempotent)
{
    const FakeFinsPeer peer(answer_counting);
    FinsUdpClient client(options_for(peer));
    std::vector<std::uint16_t> words(1, 0);
    CHECK(!client.is_open());
    auto result = client.read_dm_words(0, words);
    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, FinsErrorKind::NotOpen);

    client.close(); // before open
    open_or_fail(client);
    CHECK(client.read_dm_words(0, words).ok());
    client.close();
    client.close();
    CHECK(!client.is_open());
    result = client.read_dm_words(0, words);
    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, FinsErrorKind::NotOpen);

    open_or_fail(client); // re-open works
    CHECK(client.read_dm_words(0, words).ok());
    CHECK(peer.requests().size() == 2);
}

FINS_TEST(FinsUdpClient, OpenReportsLocalBindFailure)
{
    const int holder = ieg::fins::testing::open_loopback_udp();
    const FakeFinsPeer peer(answer_counting);
    auto options = options_for(peer);
    options.local_port = ieg::fins::testing::local_port_of(holder); // already bound on loopback
    FinsUdpClient client(options);
    const auto opened = client.open();
    ::close(holder);
    REQUIRE(!opened.ok());
    CHECK_SAME(opened.error().kind, FinsErrorKind::SocketError);
    CHECK(opened.error().system_errno.has_value());
    CHECK(!client.is_open());
}

FINS_TEST(FinsUdpClient, RejectsInvalidOptions)
{
    const auto base = FinsUdpClientOptions{.host = "127.0.0.1",
                                           .port = 9600,
                                           .local_port = 0,
                                           .route = kRoute,
                                           .timeout = 1000ms,
                                           .limits = {},
                                           .first_sid = 1};
    const auto rejects = [](const FinsUdpClientOptions& options) {
        try {
            validate_options(options);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    CHECK(!rejects(base));
    auto o = base;
    o.host.clear();
    CHECK(rejects(o));
    o = base;
    o.port = 0;
    CHECK(rejects(o));
    o = base;
    o.timeout = 0ms;
    CHECK(rejects(o));
    o = base;
    o.timeout = 60'001ms;
    CHECK(rejects(o));
    o = base;
    o.route.plc.node = 0;
    CHECK(rejects(o));
    o = base;
    o.route.plc.node = 255; // broadcast: never for a read
    CHECK(rejects(o));
    o = base;
    o.route.gateway.node = 0;
    CHECK(rejects(o));
    o = base;
    o.route.gateway.node = o.route.plc.node;
    CHECK(rejects(o));
    o = base;
    o.route.plc.network = 128;
    CHECK(rejects(o));
    o = base;
    o.route.gateway_count = 8;
    CHECK(rejects(o));
    o = base;
    o.limits.max_words_per_read = 0;
    CHECK(rejects(o));
    o = base;
    o.limits.max_words_per_read = kMaxDmWordsPerRead + 1U;
    CHECK(rejects(o));
    o = base;
    o.limits.dm_area_words = 0;
    CHECK(rejects(o));
    o = base;
    o.first_sid = 0;
    CHECK(rejects(o));

    bool constructor_threw = false;
    try {
        const FinsUdpClient client(o);
    } catch (const std::invalid_argument&) {
        constructor_threw = true;
    }
    CHECK(constructor_threw);
}

} // namespace

FINS_TEST_MAIN()
