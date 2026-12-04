// SlmpTcpClient against an in-process fake PLC over loopback TCP (fake_slmp_server.hpp):
// request bytes on the wire, stream reassembly, end codes, framing violations, timeouts,
// connection loss and reconnection, requests rejected before any I/O, option validation.
#include "ieg/slmp/slmp_tcp_client.hpp"
#include "slmp/fake_slmp_server.hpp"
#include "slmp/slmp_test_harness.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace ieg::slmp;
using namespace std::chrono_literals;
using ieg::slmp::testing::Bytes;
using ieg::slmp::testing::FakeSlmpServer;
using ieg::slmp::testing::fragmented;
using ieg::slmp::testing::make_error_response;
using ieg::slmp::testing::make_response;
using ieg::slmp::testing::request_head_device;
using ieg::slmp::testing::request_point_count;
using ieg::slmp::testing::ServerAction;
using ieg::slmp::testing::word_bytes;

using Actions = std::vector<ServerAction>;

SlmpTcpClientOptions options_for(const FakeSlmpServer& server)
{
    SlmpTcpClientOptions options;
    options.host = "127.0.0.1";
    options.port = server.port();
    options.timeout = 500ms;
    options.connect_timeout = 500ms;
    return options;
}

void open_or_fail(SlmpTcpClient& client)
{
    const auto opened = client.open();
    if (!opened.ok()) {
        ::ieg::slmp::testing::report_failure(__FILE__, __LINE__,
                                             "open() failed: " + opened.error().detail);
        throw ::ieg::slmp::testing::RequireFailed{};
    }
}

std::optional<SlmpErrorKind> kind_of(const DReadResult& result)
{
    return result.ok() ? std::optional<SlmpErrorKind>{} : std::optional{result.error().kind};
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

// Answers every read with words whose value is head device + index.
Actions answer_counting(const Bytes& request)
{
    std::vector<std::uint16_t> words;
    const auto head = request_head_device(request);
    for (std::uint16_t i = 0; i < request_point_count(request); ++i) {
        words.push_back(static_cast<std::uint16_t>(head + i));
    }
    return {{.bytes = make_response(request, 0x0000, word_bytes(words))}};
}

// ---- Success paths -----------------------------------------------------------------------------

SLMP_TEST(SlmpTcpClient, ReadsDWordsOverTcp)
{
    const FakeSlmpServer server([](const Bytes& request) {
        return Actions{
            {.bytes = make_response(request, 0x0000, word_bytes({0x0001, 0x1234, 0xFFFE}))}};
    });
    auto options = options_for(server);
    options.monitoring_timer = 0x0010;
    SlmpTcpClient client(options);
    open_or_fail(client);
    CHECK(client.is_open());

    std::vector<std::uint16_t> words(3, 0);
    const auto result = client.read_d_words(100, words);
    REQUIRE(result.ok());
    CHECK_SAME(result.value(), (DReadInfo{.start = 100, .count = 3}));
    CHECK_SAME(words, (std::vector<std::uint16_t>{0x0001, 0x1234, 0xFFFE}));

    // The exact request on the wire (fixture A with 3 points).
    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    const Bytes expected{0x50, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x0C, 0x00, 0x10, 0x00,
                         0x01, 0x04, 0x00, 0x00, 0x64, 0x00, 0x00, 0xA8, 0x03, 0x00};
    CHECK_SAME(requests[0], expected);

    const auto& stats = client.stats();
    CHECK_EQ(stats.connects, 1U);
    CHECK_EQ(stats.requests_sent, 1U);
    CHECK_EQ(stats.responses_accepted, 1U);
    CHECK_EQ(stats.connection_losses, 0U);
}

SLMP_TEST(SlmpTcpClient, SequentialReadsShareOneConnection)
{
    const FakeSlmpServer server(answer_counting);
    SlmpTcpClient client(options_for(server));
    open_or_fail(client);
    for (const std::uint32_t start : {0U, 10U, 7999U}) {
        std::vector<std::uint16_t> words(1, 0);
        const auto result = client.read_d_words(start, words);
        REQUIRE(result.ok());
        CHECK_EQ(words[0], start);
    }
    CHECK_EQ(server.connections(), 1U);
    CHECK_EQ(server.requests().size(), 3U);
    CHECK_EQ(client.stats().requests_sent, 3U);
}

SLMP_TEST(SlmpTcpClient, RoutingAndMonitoringTimerAreSentAndEchoChecked)
{
    const FakeSlmpServer server(answer_counting);
    auto options = options_for(server);
    options.route =
        SlmpRoute{.network = 0x01, .station = 0x02, .module_io = 0x03E0, .multidrop = 0x05};
    options.monitoring_timer = 0x1234;
    SlmpTcpClient client(options);
    open_or_fail(client);
    std::vector<std::uint16_t> words(2, 0);
    REQUIRE(client.read_d_words(0x10, words).ok());
    CHECK_SAME(words, (std::vector<std::uint16_t>{0x10, 0x11}));
    const auto request = server.requests().at(0);
    CHECK_SAME(Bytes(request.begin() + 2, request.begin() + 7),
               (Bytes{0x01, 0x02, 0xE0, 0x03, 0x05}));
    CHECK_EQ(request[9], 0x34);
    CHECK_EQ(request[10], 0x12);
}

SLMP_TEST(SlmpTcpClient, ReassemblesAResponseSplitIntoSegments)
{
    // One byte per segment, 3 ms apart: the header and the data arrive in many recv() calls.
    const FakeSlmpServer server([](const Bytes& request) {
        return fragmented(make_response(request, 0x0000, word_bytes({0xBEEF, 0x0102})), 1, 3ms);
    });
    SlmpTcpClient client(options_for(server));
    open_or_fail(client);
    std::vector<std::uint16_t> words(2, 0);
    const auto result = client.read_d_words(5, words);
    REQUIRE(result.ok());
    CHECK_SAME(words, (std::vector<std::uint16_t>{0xBEEF, 0x0102}));

    // Split inside the data-length field and inside a word.
    const FakeSlmpServer split([](const Bytes& request) {
        const auto response = make_response(request, 0x0000, word_bytes({0xBEEF, 0x0102}));
        return Actions{{.bytes = Bytes(response.begin(), response.begin() + 8)},
                       {.bytes = Bytes(response.begin() + 8, response.begin() + 12), .delay = 20ms},
                       {.bytes = Bytes(response.begin() + 12, response.end()), .delay = 20ms}};
    });
    SlmpTcpClient second(options_for(split));
    open_or_fail(second);
    std::vector<std::uint16_t> again(2, 0);
    REQUIRE(second.read_d_words(5, again).ok());
    CHECK_SAME(again, (std::vector<std::uint16_t>{0xBEEF, 0x0102}));
}

SLMP_TEST(SlmpTcpClient, ReadsTheMaximumOf960Words)
{
    const FakeSlmpServer server(answer_counting);
    auto options = options_for(server);
    options.limits.d_area_words = 12'288;
    SlmpTcpClient client(options);
    open_or_fail(client);
    std::vector<std::uint16_t> words(kMaxWordsPerRead, 0);
    REQUIRE(client.read_d_words(1000, words).ok());
    CHECK_EQ(words.front(), 1000);
    CHECK_EQ(words.back(), 1000 + 959);
}

SLMP_TEST(SlmpTcpClient, ResolvesAHostName)
{
    const FakeSlmpServer server(answer_counting);
    auto options = options_for(server);
    options.host = "localhost";
    SlmpTcpClient client(options);
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    CHECK(client.read_d_words(3, words).ok());
}

// ---- PLC-reported failures ---------------------------------------------------------------------

SLMP_TEST(SlmpTcpClient, EndCodeIsReportedRawAndKeepsTheConnection)
{
    int call = 0;
    const FakeSlmpServer server([&call](const Bytes& request) {
        ++call;
        if (call == 1) {
            return Actions{{.bytes = make_error_response(request, 0xC051)}};
        }
        return answer_counting(request);
    });
    SlmpTcpClient client(options_for(server));
    open_or_fail(client);

    std::vector<std::uint16_t> words(2, 0x5A5A);
    const auto result = client.read_d_words(0, words);
    REQUIRE(!result.ok());
    CHECK_SAME(result.error().kind, SlmpErrorKind::EndCode);
    CHECK_SAME(result.error().end_code, std::optional<std::uint16_t>{0xC051});
    CHECK_SAME(diagnostic(result.error()), std::string{"slmp_end_code_0xC051"});
    CHECK(contains(result.error().detail, "command 0x0401"));
    CHECK(result.error().request_sent);
    CHECK_SAME(words, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
    CHECK(client.is_open());
    CHECK_EQ(client.stats().end_code_errors, 1U);

    // The frame was consumed completely: the next read works on the same connection.
    REQUIRE(client.read_d_words(20, words).ok());
    CHECK_SAME(words, (std::vector<std::uint16_t>{20, 21}));
    CHECK_EQ(server.connections(), 1U);
}

SLMP_TEST(SlmpTcpClient, EndCodeWithoutErrorInformationIsAnEndCode)
{
    const FakeSlmpServer server([](const Bytes& request) {
        return Actions{{.bytes = make_response(request, 0x4031, {})}};
    });
    SlmpTcpClient client(options_for(server));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    const auto result = client.read_d_words(0, words);
    REQUIRE(!result.ok());
    CHECK_SAME(diagnostic(result.error()), std::string{"slmp_end_code_0x4031"});
    CHECK(client.is_open());
}

// ---- Framing violations: the stream is out of step, the connection is closed -----------------

SLMP_TEST(SlmpTcpClient, MalformedResponsesCloseTheConnection)
{
    struct Case
    {
        const char* name;
        std::function<Bytes(const Bytes&)> build;
        const char* detail;
    };
    const std::vector<Case> cases{
        {"request subheader echoed",
         [](const Bytes& request) {
             auto bytes = make_response(request, 0x0000, word_bytes({1, 2}));
             bytes[0] = 0x50;
             return bytes;
         },
         "bad_subheader"},
        {"other station",
         [](const Bytes& request) {
             auto bytes = make_response(request, 0x0000, word_bytes({1, 2}));
             bytes[3] = 0x01;
             return bytes;
         },
         "route_mismatch"},
        {"data length 1",
         [](const Bytes& request) {
             auto bytes = make_response(request, 0x0000, {});
             bytes[7] = 0x01;
             bytes.pop_back();
             return bytes;
         },
         "data_length_too_small"},
        {"data length larger than any answer",
         [](const Bytes& request) {
             auto bytes = make_response(request, 0x0000, word_bytes({1, 2}));
             bytes[7] = 0x00;
             bytes[8] = 0x10; // 4096 bytes announced, never sent
             return bytes;
         },
         "data_length_too_large"},
        {"one word for a two-word read",
         [](const Bytes& request) { return make_response(request, 0x0000, word_bytes({1})); },
         "length_mismatch"},
    };
    for (const auto& test : cases) {
        const FakeSlmpServer server(
            [&test](const Bytes& request) { return Actions{{.bytes = test.build(request)}}; });
        SlmpTcpClient client(options_for(server));
        open_or_fail(client);
        std::vector<std::uint16_t> words(2, 0x5A5A);
        const auto started = std::chrono::steady_clock::now();
        const auto result = client.read_d_words(0, words);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        if (kind_of(result) != SlmpErrorKind::MalformedResponse ||
            !contains(result.error().detail, test.detail)) {
            ::ieg::slmp::testing::report_failure(
                __FILE__, __LINE__,
                std::string{test.name} + ": " +
                    (result.ok() ? std::string{"accepted"} : result.error().detail));
        }
        CHECK(elapsed < 400ms); // decided from the header; never waits for announced bytes
        CHECK(!result.ok() && result.error().request_sent);
        CHECK_SAME(words, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
        CHECK(!client.is_open());
        CHECK_EQ(client.stats().malformed_responses, 1U);
        CHECK_EQ(client.stats().connection_losses, 1U);
        CHECK(server.wait_disconnected(1s));
    }
}

SLMP_TEST(SlmpTcpClient, UnsolicitedBytesBeforeARequestCloseTheConnectionWithoutSending)
{
    // The first response is sent twice: the duplicate is pending when the next read starts.
    const FakeSlmpServer server([](const Bytes& request) {
        const auto response = make_response(request, 0x0000, word_bytes({7}));
        return Actions{{.bytes = response}, {.bytes = response}};
    });
    SlmpTcpClient client(options_for(server));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    REQUIRE(client.read_d_words(0, words).ok());
    REQUIRE(server.wait_handled(1, 1s));
    std::this_thread::sleep_for(20ms);

    const auto result = client.read_d_words(0, words);
    CHECK_SAME(kind_of(result), std::optional{SlmpErrorKind::MalformedResponse});
    CHECK(!result.error().request_sent);
    CHECK(!client.is_open());
    CHECK_EQ(server.requests().size(), 1U); // nothing was sent
    CHECK_EQ(client.stats().requests_sent, 1U);

    open_or_fail(client); // the owner re-opens: a fresh, clean stream
    REQUIRE(client.read_d_words(0, words).ok());
    CHECK_EQ(server.connections(), 2U);
}

// ---- Timeouts and connection loss --------------------------------------------------------------

SLMP_TEST(SlmpTcpClient, TimeoutClosesTheConnectionAndReopenRecovers)
{
    int call = 0;
    const FakeSlmpServer server([&call](const Bytes& request) {
        ++call;
        return call == 1 ? Actions{} : answer_counting(request); // first request: no answer
    });
    auto options = options_for(server);
    options.timeout = 100ms;
    SlmpTcpClient client(options);
    open_or_fail(client);

    std::vector<std::uint16_t> words(1, 0x5A5A);
    const auto started = std::chrono::steady_clock::now();
    const auto result = client.read_d_words(0, words);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK_SAME(kind_of(result), std::optional{SlmpErrorKind::Timeout});
    CHECK(contains(result.error().detail, "0 of 9 response bytes"));
    CHECK(result.error().request_sent);
    CHECK(elapsed >= 100ms);
    CHECK(elapsed < 400ms);
    CHECK(!client.is_open());
    CHECK_EQ(client.stats().timeouts, 1U);
    CHECK_EQ(words[0], 0x5A5A);

    CHECK_SAME(kind_of(client.read_d_words(0, words)), std::optional{SlmpErrorKind::NotOpen});
    open_or_fail(client);
    REQUIRE(client.read_d_words(4, words).ok());
    CHECK_EQ(words[0], 4);
    CHECK_EQ(server.connections(), 2U);
}

SLMP_TEST(SlmpTcpClient, PartialResponseThenSilenceTimesOut)
{
    const FakeSlmpServer server([](const Bytes& request) {
        const auto response = make_response(request, 0x0000, word_bytes({1, 2}));
        return Actions{{.bytes = Bytes(response.begin(), response.begin() + 12)}};
    });
    auto options = options_for(server);
    options.timeout = 100ms;
    SlmpTcpClient client(options);
    open_or_fail(client);
    std::vector<std::uint16_t> words(2, 0);
    const auto result = client.read_d_words(0, words);
    CHECK_SAME(kind_of(result), std::optional{SlmpErrorKind::Timeout});
    CHECK(contains(result.error().detail, "12 of 15 response bytes"));
    CHECK(!client.is_open());
}

SLMP_TEST(SlmpTcpClient, PeerCloseBeforeOrDuringAResponseIsConnectionClosed)
{
    const FakeSlmpServer before(
        [](const Bytes&) { return Actions{{.bytes = {}, .delay = 0ms, .close_after = true}}; });
    SlmpTcpClient client(options_for(before));
    open_or_fail(client);
    std::vector<std::uint16_t> words(2, 0);
    auto result = client.read_d_words(0, words);
    CHECK_SAME(kind_of(result), std::optional{SlmpErrorKind::ConnectionClosed});
    CHECK(contains(result.error().detail, "0 of 9"));
    CHECK(result.error().request_sent);
    CHECK(!client.is_open());
    CHECK_EQ(client.stats().connection_losses, 1U);

    const FakeSlmpServer during([](const Bytes& request) {
        const auto response = make_response(request, 0x0000, word_bytes({1, 2}));
        return Actions{
            {.bytes = Bytes(response.begin(), response.begin() + 11), .close_after = true}};
    });
    SlmpTcpClient second(options_for(during));
    open_or_fail(second);
    result = second.read_d_words(0, words);
    CHECK_SAME(kind_of(result), std::optional{SlmpErrorKind::ConnectionClosed});
    CHECK(contains(result.error().detail, "11 of 15"));
    CHECK(!second.is_open());
}

SLMP_TEST(SlmpTcpClient, PeerCloseWhileIdleIsDetectedBeforeSending)
{
    const FakeSlmpServer server([](const Bytes& request) {
        auto actions = answer_counting(request);
        actions.back().close_after = true; // answer, then close the connection
        return actions;
    });
    SlmpTcpClient client(options_for(server));
    open_or_fail(client);
    std::vector<std::uint16_t> words(1, 0);
    REQUIRE(client.read_d_words(0, words).ok());
    REQUIRE(server.wait_handled(1, 1s));
    std::this_thread::sleep_for(20ms);

    const auto result = client.read_d_words(0, words);
    CHECK_SAME(kind_of(result), std::optional{SlmpErrorKind::ConnectionClosed});
    CHECK(contains(result.error().detail, "idle"));
    CHECK(!result.error().request_sent);
    CHECK_EQ(client.stats().requests_sent, 1U);
    CHECK(!client.is_open());
}

SLMP_TEST(SlmpTcpClient, ConnectionRefusedIsConnectFailed)
{
    SlmpTcpClientOptions options;
    options.host = "127.0.0.1";
    options.port = ieg::slmp::testing::unused_loopback_port();
    SlmpTcpClient client(options);
    const auto opened = client.open();
    REQUIRE(!opened.ok());
    CHECK_SAME(opened.error().kind, SlmpErrorKind::ConnectFailed);
    CHECK_SAME(opened.error().system_errno, std::optional<int>{ECONNREFUSED});
    CHECK(!client.is_open());
    CHECK_EQ(client.stats().connect_failures, 1U);
}

SLMP_TEST(SlmpTcpClient, ConnectTimeoutIsBounded)
{
    // A listener that never accepts and whose backlog is full: further SYNs are dropped, so the
    // connection attempt hangs (Linux, tcp_abort_on_overflow = 0).
    const int listener = ieg::slmp::testing::open_loopback_listener(0);
    const auto port = ieg::slmp::testing::local_port_of(listener);
    std::vector<int> fillers;
    for (int i = 0; i < 4; ++i) {
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        REQUIRE(fd >= 0);
        fillers.push_back(fd);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        const int connected =
            ::connect(fd, ieg::slmp::testing::as_sockaddr(address), sizeof(address));
        CHECK(connected == 0 || errno == EINPROGRESS);
    }
    std::this_thread::sleep_for(50ms);

    SlmpTcpClientOptions options;
    options.host = "127.0.0.1";
    options.port = port;
    options.connect_timeout = 150ms;
    SlmpTcpClient client(options);
    const auto started = std::chrono::steady_clock::now();
    const auto opened = client.open();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    for (const int fd : fillers) {
        ::close(fd);
    }
    ::close(listener);

    REQUIRE(!opened.ok());
    CHECK_SAME(opened.error().kind, SlmpErrorKind::ConnectFailed);
    CHECK_SAME(opened.error().system_errno, std::optional<int>{ETIMEDOUT});
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 1000ms);
}

SLMP_TEST(SlmpTcpClient, UnresolvableHostIsConnectFailed)
{
    SlmpTcpClientOptions options;
    options.host = "slmp-test.invalid"; // RFC 6761: never resolves
    options.port = 5000;
    SlmpTcpClient client(options);
    const auto opened = client.open();
    REQUIRE(!opened.ok());
    CHECK_SAME(opened.error().kind, SlmpErrorKind::ConnectFailed);
    CHECK(contains(opened.error().detail, "cannot resolve"));
}

// ---- Rejected before any I/O -------------------------------------------------------------------

SLMP_TEST(SlmpTcpClient, InvalidRequestsAreRejectedBeforeSending)
{
    const FakeSlmpServer server(answer_counting);
    auto options = options_for(server);
    options.limits = {.max_words_per_read = 10, .d_area_words = 8000};
    SlmpTcpClient client(options);
    open_or_fail(client);

    std::vector<std::uint16_t> none;
    std::vector<std::uint16_t> eleven(11, 0);
    std::vector<std::uint16_t> two(2, 0);
    std::vector<std::uint16_t> too_many(kMaxWordsPerRead + 1U, 0);
    const std::optional invalid{SlmpErrorKind::InvalidRequest};
    const auto rejected = client.read_d_words(0, none);
    CHECK(!rejected.ok() && !rejected.error().request_sent);
    CHECK_SAME(kind_of(client.read_d_words(0, none)), invalid);       // zero count
    CHECK_SAME(kind_of(client.read_d_words(0, eleven)), invalid);     // above configured limit
    CHECK_SAME(kind_of(client.read_d_words(0, too_many)), invalid);   // above the hard cap
    CHECK_SAME(kind_of(client.read_d_words(7999, two)), invalid);     // beyond the D area
    CHECK_SAME(kind_of(client.read_d_words(0xFFFFFF, two)), invalid); // 24-bit overflow

    std::this_thread::sleep_for(50ms);
    CHECK(server.requests().empty());
    CHECK_EQ(client.stats().requests_sent, 0U);
    CHECK(client.is_open()); // the connection is unaffected
    CHECK(client.read_d_words(7998, two).ok());
}

SLMP_TEST(SlmpTcpClient, ReadWithoutOpenFailsAndCloseIsIdempotent)
{
    const FakeSlmpServer server(answer_counting);
    SlmpTcpClient client(options_for(server));
    std::vector<std::uint16_t> words(1, 0);
    CHECK(!client.is_open());
    CHECK_SAME(kind_of(client.read_d_words(0, words)), std::optional{SlmpErrorKind::NotOpen});

    client.close(); // before open
    open_or_fail(client);
    CHECK(client.read_d_words(0, words).ok());
    client.close();
    client.close();
    CHECK(!client.is_open());
    CHECK_SAME(kind_of(client.read_d_words(0, words)), std::optional{SlmpErrorKind::NotOpen});
    CHECK_EQ(client.stats().connection_losses, 0U); // a deliberate close is not a loss

    open_or_fail(client); // re-open works
    CHECK(client.read_d_words(0, words).ok());
    open_or_fail(client); // re-open while open replaces the connection
    CHECK(client.read_d_words(0, words).ok());
    CHECK_EQ(server.requests().size(), 3U);
    CHECK_EQ(client.stats().connects, 3U);
}

SLMP_TEST(SlmpTcpClient, RejectsInvalidOptions)
{
    SlmpTcpClientOptions base;
    base.host = "127.0.0.1";
    base.port = 5000;
    const auto rejects = [](const SlmpTcpClientOptions& options) {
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
    o.port = 0; // no default port
    CHECK(rejects(o));
    o = base;
    o.monitoring_timer = 0; // "wait indefinitely"
    CHECK(rejects(o));
    o = base;
    o.timeout = 0ms;
    CHECK(rejects(o));
    o = base;
    o.timeout = 60'001ms;
    CHECK(rejects(o));
    o = base;
    o.connect_timeout = 0ms;
    CHECK(rejects(o));
    o = base;
    o.connect_timeout = 60'001ms;
    CHECK(rejects(o));
    o = base;
    o.limits.max_words_per_read = 0;
    CHECK(rejects(o));
    o = base;
    o.limits.max_words_per_read = kMaxWordsPerRead + 1U;
    CHECK(rejects(o));
    o = base;
    o.limits.d_area_words = 0;
    CHECK(rejects(o));
    o = base;
    o.limits.d_area_words = kMaxDAreaWords + 1U;
    CHECK(rejects(o));
    o = base;
    o.limits.d_area_words = kMaxDAreaWords;
    CHECK(!rejects(o));

    // Every problem is listed at once.
    o = base;
    o.host.clear();
    o.port = 0;
    try {
        validate_options(o);
        CHECK(false);
    } catch (const std::invalid_argument& error) {
        const std::string message = error.what();
        CHECK(contains(message, "host"));
        CHECK(contains(message, "port"));
    }

    bool constructor_threw = false;
    try {
        const SlmpTcpClient client(o);
    } catch (const std::invalid_argument&) {
        constructor_threw = true;
    }
    CHECK(constructor_threw);
}

} // namespace

SLMP_TEST_MAIN()
