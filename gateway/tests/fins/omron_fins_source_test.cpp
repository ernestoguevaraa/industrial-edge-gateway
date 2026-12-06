// OmronFinsSource: lifecycle, polling and grouping, decoding, error handling, status, backoff.
// Most cases use a fake PLC and a manual clock; one polls a fake PLC over real UDP.

#include "fins/fake_fins_peer.hpp"
#include "fins/fins_source_test_support.hpp"
#include "fins/fins_test_harness.hpp"
#include "ieg/fins/omron_fins_source.hpp"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace ieg::fins;
using namespace std::chrono_literals;
using ieg::acquisition::ConnectionState;
using ieg::acquisition::Item;
using ieg::acquisition::Update;
using ieg::domain::DataQuality;
using ieg::domain::TelemetryValue;
using ieg::fins::testing::FakeFinsDevice;
using ieg::fins::testing::ManualClock;
using ieg::fins::testing::SourceRecorder;

FinsPointConfig point(std::string locator, std::uint16_t address,
                      DmDataType type = DmDataType::UInt16)
{
    return FinsPointConfig{.locator = std::move(locator),
                           .point =
                               DmPoint{.address = address,
                                       .type = type,
                                       .word_order = word_width(type) == 2
                                                         ? std::optional{WordOrder::HighWordFirst}
                                                         : std::nullopt,
                                       .bit = std::nullopt,
                                       .scale = std::nullopt}};
}

FinsPointConfig bit_point(std::string locator, std::uint16_t address, std::uint8_t bit)
{
    auto configured = point(std::move(locator), address, DmDataType::Bool);
    configured.point.bit = bit;
    return configured;
}

FinsSourceConfig config_with(std::vector<FinsPointConfig> points)
{
    return FinsSourceConfig{
        .source_id = "plc-1",
        .client = FinsUdpClientOptions{.host = "127.0.0.1",
                                       .port = 9600,
                                       .local_port = 0,
                                       .route = {.plc = {.network = 0, .node = 10, .unit = 0},
                                                 .gateway = {.network = 0, .node = 20, .unit = 0},
                                                 .gateway_count = 2},
                                       .timeout = 500ms,
                                       .limits = {},
                                       .first_sid = 1},
        .poll_interval = 1000ms,
        .points = std::move(points)};
}

// Deterministic options: no retry pause (no clock wait), no jitter.
FinsSourceOptions test_options()
{
    FinsSourceOptions options;
    options.retry.retry_delay = 0ms;
    options.backoff_jitter = 0.0;
    options.jitter_seed = 1;
    return options;
}

// One item per configured point, IDs 1, 2, ... in configuration order.
std::vector<Item> items_for(const FinsSourceConfig& config)
{
    std::vector<Item> items;
    items.reserve(config.points.size());
    ieg::acquisition::ItemId id = 1;
    for (const auto& configured : config.points) {
        items.push_back(Item{.id = id++, .locator = configured.locator});
    }
    return items;
}

struct Harness
{
    FakeFinsDevice device;
    std::shared_ptr<ManualClock> clock = std::make_shared<ManualClock>();
    SourceRecorder recorder;
    std::unique_ptr<OmronFinsSource> source;

    void start(const FinsSourceConfig& config, const FinsSourceOptions& options = test_options(),
               std::optional<std::vector<Item>> items = std::nullopt)
    {
        source = std::make_unique<OmronFinsSource>(
            config, [this] { return device.make_client(); }, options, clock);
        source->start(items ? *items : items_for(config), recorder.callbacks());
    }

    // Waits until the worker blocks for the `cycles`-th time (end of that many cycles).
    bool wait_cycles(std::size_t cycles) { return clock->wait_for_waits(cycles); }

    void next_cycle() { clock->advance_to_deadline(); }
};

// The updates of one item, in order.
std::vector<Update> of_item(const std::vector<Update>& updates, ieg::acquisition::ItemId item)
{
    std::vector<Update> selected;
    for (const auto& update : updates) {
        if (update.item_id == item) {
            selected.push_back(update);
        }
    }
    return selected;
}

std::optional<TelemetryValue> last_value(const std::vector<Update>& updates,
                                         ieg::acquisition::ItemId item)
{
    const auto selected = of_item(updates, item);
    return selected.empty() ? std::nullopt : selected.back().value;
}

bool rejects(const FinsSourceConfig& config, const FinsSourceOptions& options = test_options())
{
    try {
        const OmronFinsSource source(
            config, [] { return std::unique_ptr<IFinsClient>{}; }, options,
            std::make_shared<ManualClock>());
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

// ---- Construction and lifecycle ----------------------------------------------------------------

FINS_TEST(OmronFinsSource, RejectsInvalidConfiguration)
{
    const auto base = config_with({point("a", 100)});
    CHECK(!rejects(base));
    auto c = base;
    c.source_id.clear();
    CHECK(rejects(c));
    c = base;
    c.points.clear();
    CHECK(rejects(c));
    c = config_with({point("a", 100), point("a", 101)}); // duplicate locator
    CHECK(rejects(c));
    c = config_with({point("", 100)});
    CHECK(rejects(c));
    c = config_with({point("a", 100, DmDataType::Bool)}); // bool without bit
    CHECK(rejects(c));
    c = config_with({point("a", 32'767, DmDataType::UInt32)}); // beyond D32767
    CHECK(rejects(c));
    c = base;
    c.client.limits.dm_area_words = 100; // D100 outside a smaller configured DM area
    CHECK(rejects(c));
    c = base;
    c.poll_interval = 0ms;
    CHECK(rejects(c));
    c = base;
    c.client.timeout = 1001ms; // longer than the poll interval
    CHECK(rejects(c));
    c = base;
    c.client.route.plc.node = 0; // invalid client options
    CHECK(rejects(c));
    auto options = test_options();
    options.retry.max_attempts = 0;
    CHECK(rejects(base, options));
    options = test_options();
    options.backoff_jitter = 1.0;
    CHECK(rejects(base, options));

    // Every problem is listed in one message.
    c = config_with({point("x", 100, DmDataType::Float32)});
    c.points[0].point.word_order.reset(); // float32 without word order
    c.source_id.clear();
    try {
        const OmronFinsSource source(c, [] { return std::unique_ptr<IFinsClient>{}; });
        CHECK(false);
    } catch (const std::invalid_argument& error) {
        const std::string message = error.what();
        CHECK(message.find("source_id") != std::string::npos);
        CHECK(message.find("invalid_word_order") != std::string::npos);
    }
}

FINS_TEST(OmronFinsSource, StartValidatesTheRequestWithoutConsumingTheSingleStart)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("b", 101)});
    h.source = std::make_unique<OmronFinsSource>(
        config, [&h] { return h.device.make_client(); }, test_options(), h.clock);
    const auto invalid = [&h](std::vector<Item> items, ieg::acquisition::Callbacks callbacks) {
        try {
            h.source->start(std::move(items), std::move(callbacks));
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    CHECK(invalid({}, h.recorder.callbacks()));
    CHECK(invalid({Item{.id = 1, .locator = "a"}}, {}));
    CHECK(invalid({Item{.id = 1, .locator = "unknown"}}, h.recorder.callbacks()));
    CHECK(invalid({Item{.id = 1, .locator = "a"}, Item{.id = 1, .locator = "b"}},
                  h.recorder.callbacks()));
    CHECK(invalid({Item{.id = 1, .locator = "a"}, Item{.id = 2, .locator = "a"}},
                  h.recorder.callbacks()));

    h.source->start(items_for(config), h.recorder.callbacks()); // still startable
    REQUIRE(h.wait_cycles(1));
    bool second_start_rejected = false;
    try {
        h.source->start(items_for(config), h.recorder.callbacks());
    } catch (const std::logic_error&) {
        second_start_rejected = true;
    }
    CHECK(second_start_rejected);
    h.source->stop();
    h.source->stop(); // idempotent
}

FINS_TEST(OmronFinsSource, StopBeforeStartAndStopIsFinal)
{
    Harness h;
    const auto config = config_with({point("a", 100)});
    h.source = std::make_unique<OmronFinsSource>(
        config, [&h] { return h.device.make_client(); }, test_options(), h.clock);
    h.source->stop(); // before start
    bool rejected = false;
    try {
        h.source->start(items_for(config), h.recorder.callbacks());
    } catch (const std::logic_error&) {
        rejected = true;
    }
    CHECK(rejected);

    Harness running;
    running.start(config);
    REQUIRE(running.wait_cycles(1));
    running.source->stop(); // ends the poll wait at once
    const auto updates = running.recorder.updates().size();
    const auto statuses = running.recorder.statuses().size();
    running.next_cycle();
    std::this_thread::sleep_for(20ms);
    CHECK_EQ(running.recorder.updates().size(), updates);
    CHECK_EQ(running.recorder.statuses().size(), statuses); // no Disconnected on a stop
    CHECK_EQ(running.device.closes(), 1);
}

// ---- Polling, grouping and decoding ------------------------------------------------------------

FINS_TEST(OmronFinsSource, PollsGroupedBlocksAndDecodesEveryType)
{
    Harness h;
    auto scaled = point("scaled", 104);
    scaled.point.scale = 0.1;
    auto low_first = point("u32", 200, DmDataType::UInt32);
    low_first.point.word_order = WordOrder::LowWordFirst;
    const auto config = config_with({point("u16", 100), point("i16", 101, DmDataType::Int16),
                                     point("f32", 102, DmDataType::Float32), scaled,
                                     bit_point("flag", 110, 3), low_first});
    h.device.set_words(100, {0xFFFE, 0xFFFE, 0x4049, 0x0FDB, 1234});
    h.device.set_words(110, {0x0008});
    h.device.set_words(200, {0x0002, 0x0001}); // low word first: 0x00010002
    h.start(config);
    REQUIRE(h.wait_cycles(1));

    // D100..D104 in one read, D110 and D200..D201 separately (no gap bridging by default).
    CHECK_SAME(h.device.requests(),
               (std::vector<FakeFinsDevice::Request>{{.start = 100, .count = 5},
                                                     {.start = 110, .count = 1},
                                                     {.start = 200, .count = 2}}));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 6);
    CHECK_SAME(last_value(updates, 1), std::optional<TelemetryValue>{std::uint64_t{65534}});
    CHECK_SAME(last_value(updates, 2), std::optional<TelemetryValue>{std::int64_t{-2}});
    CHECK_SAME(last_value(updates, 3), std::optional<TelemetryValue>{
                                           static_cast<double>(std::bit_cast<float>(0x40490FDBU))});
    CHECK_SAME(last_value(updates, 4), std::optional<TelemetryValue>{1234 * 0.1});
    CHECK_SAME(last_value(updates, 5), std::optional<TelemetryValue>{true});
    CHECK_SAME(last_value(updates, 6), std::optional<TelemetryValue>{std::uint64_t{0x00010002}});
    for (const auto& update : updates) {
        CHECK_SAME(update.source_id, std::string{"plc-1"});
        CHECK_SAME(update.quality, DataQuality::Good);
        CHECK(!update.source_timestamp.has_value());
        CHECK(!update.native_status.has_value());
        CHECK(update.diagnostic.empty());
    }
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{ConnectionState::Connecting,
                                                                  ConnectionState::Connected}));

    // The next cycle starts one poll interval later and reads the same blocks again.
    CHECK_SAME(h.clock->deadlines(), std::vector{ManualClock::start() + 1000ms});
    h.device.set_words(100, {7});
    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    CHECK_EQ(h.device.requests().size(), 6U);
    CHECK_SAME(last_value(h.recorder.updates(), 1),
               std::optional<TelemetryValue>{std::uint64_t{7}});
    CHECK_EQ(h.recorder.states().size(), 2U); // no repeated Connected
    CHECK_SAME(h.clock->deadlines().back(), ManualClock::start() + 2000ms);
}

FINS_TEST(OmronFinsSource, GapBridgingAndWordLimitShapeTheRequests)
{
    const auto config_points = std::vector{point("a", 100), point("b", 104), point("c", 200)};
    {
        Harness h;
        auto options = test_options();
        options.max_gap_words = 3;
        h.start(config_with(config_points), options);
        REQUIRE(h.wait_cycles(1));
        CHECK_SAME(h.device.requests(),
                   (std::vector<FakeFinsDevice::Request>{{.start = 100, .count = 5},
                                                         {.start = 200, .count = 1}}));
    }
    {
        Harness h;
        auto config = config_with({point("a", 0), point("b", 1), point("c", 2), point("d", 3)});
        config.client.limits.max_words_per_read = 3;
        h.start(config);
        REQUIRE(h.wait_cycles(1));
        CHECK_SAME(h.device.requests(), (std::vector<FakeFinsDevice::Request>{
                                            {.start = 0, .count = 3}, {.start = 3, .count = 1}}));
    }
}

FINS_TEST(OmronFinsSource, OnlyRequestedItemsAreRead)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("b", 101), point("c", 300)});
    h.start(config, test_options(), std::vector{Item{.id = 42, .locator = "c"}});
    REQUIRE(h.wait_cycles(1));
    CHECK_SAME(h.device.requests(),
               (std::vector<FakeFinsDevice::Request>{{.start = 300, .count = 1}}));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 1);
    CHECK_EQ(updates[0].item_id, 42U);
}

FINS_TEST(OmronFinsSource, DecodingFailuresArePerPoint)
{
    Harness h;
    const auto config = config_with({point("ok", 100), point("nan", 101, DmDataType::Float32)});
    h.device.set_words(100, {5, 0x7FC0, 0x0000});
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 2);
    CHECK_SAME(updates[0].quality, DataQuality::Good);
    CHECK_SAME(updates[1].quality, DataQuality::Bad);
    CHECK(!updates[1].value.has_value());
    CHECK_SAME(updates[1].diagnostic, std::string{"decode_non_finite_value"});
}

// ---- Error handling ----------------------------------------------------------------------------

FINS_TEST(OmronFinsSource, EndCodeMarksOnlyItsBlockBadAndIsNotRetried)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("b", 101), point("c", 200)});
    h.device.set_words(200, {9});
    h.device.push_fault(FinsErrorKind::EndCode, 0x1234); // first block (D100..D101)
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    CHECK_SAME(h.device.requests(), (std::vector<FakeFinsDevice::Request>{
                                        {.start = 100, .count = 2}, {.start = 200, .count = 1}}));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 3);
    for (const auto& update : {updates[0], updates[1]}) {
        CHECK_SAME(update.quality, DataQuality::Bad);
        CHECK(!update.value.has_value());
        CHECK_SAME(update.native_status, std::optional<std::uint32_t>{0x1234});
        CHECK_SAME(update.diagnostic, std::string{"fins_end_code_0x1234"});
    }
    CHECK_SAME(updates[2].quality, DataQuality::Good);
    // The PLC answered: Connected, never Disconnected.
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{ConnectionState::Connecting,
                                                                  ConnectionState::Connected}));
}

FINS_TEST(OmronFinsSource, TimeoutIsRetriedThenEndsTheCycleAndRecovers)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("c", 200)});
    h.device.set_words(100, {1});
    h.device.push_fault(FinsErrorKind::Timeout);
    h.device.push_fault(FinsErrorKind::Timeout);
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    // Two attempts for the first block (default max_attempts 2), the second block not attempted.
    CHECK_SAME(h.device.requests(), (std::vector<FakeFinsDevice::Request>{
                                        {.start = 100, .count = 1}, {.start = 100, .count = 1}}));
    auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 2);
    for (const auto& update : updates) {
        CHECK_SAME(update.quality, DataQuality::Bad);
        CHECK_SAME(update.diagnostic, std::string{"timeout"});
        CHECK(!update.native_status.has_value());
    }
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{ConnectionState::Connecting,
                                                                  ConnectionState::Disconnected}));
    CHECK(h.recorder.statuses().back().detail.find("timeout") != std::string::npos);

    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    updates = h.recorder.updates();
    REQUIRE(updates.size() == 4);
    CHECK_SAME(updates[2].quality, DataQuality::Good);
    CHECK_SAME(updates[3].quality, DataQuality::Good);
    CHECK_SAME(h.recorder.states().back(), ConnectionState::Connected);
    CHECK_EQ(h.device.opens(), 1); // a timeout does not reopen the UDP socket
}

FINS_TEST(OmronFinsSource, SingleTimeoutIsRecoveredWithinTheCycle)
{
    Harness h;
    const auto config = config_with({point("a", 100)});
    h.device.set_words(100, {3});
    h.device.push_fault(FinsErrorKind::Timeout);
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    CHECK_EQ(h.device.requests().size(), 2U);
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 1);
    CHECK_SAME(updates[0].quality, DataQuality::Good);
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{ConnectionState::Connecting,
                                                                  ConnectionState::Connected}));
}

FINS_TEST(OmronFinsSource, RetryPauseUsesTheInjectedClock)
{
    Harness h;
    auto options = test_options();
    options.retry.retry_delay = 100ms;
    h.device.push_fault(FinsErrorKind::Timeout);
    h.start(config_with({point("a", 100)}), options);
    REQUIRE(h.wait_cycles(1)); // the retry pause
    CHECK_SAME(h.clock->deadlines(), std::vector{ManualClock::start() + 100ms});
    CHECK_EQ(h.device.requests().size(), 1U);
    h.next_cycle();
    REQUIRE(h.wait_cycles(2)); // the poll wait after the successful retry
    CHECK_EQ(h.device.requests().size(), 2U);
    CHECK_SAME(h.recorder.updates().back().quality, DataQuality::Good);
    // The next cycle stays on the poll grid (1000 ms), not 1000 ms after the retry (1100 ms).
    CHECK_SAME(h.clock->deadlines(),
               (std::vector{ManualClock::start() + 100ms, ManualClock::start() + 1000ms}));
}

FINS_TEST(OmronFinsSource, SocketFailureClosesAndReopensTheClient)
{
    Harness h;
    h.device.push_fault(FinsErrorKind::ReceiveFailed);
    h.start(config_with({point("a", 100)}));
    REQUIRE(h.wait_cycles(1));
    CHECK_EQ(h.device.requests().size(), 1U); // not retried at once
    CHECK_SAME(h.recorder.updates().back().diagnostic, std::string{"receive_failed"});
    CHECK_EQ(h.device.closes(), 1);
    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    CHECK_EQ(h.device.opens(), 2);
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{
                                        ConnectionState::Connecting, ConnectionState::Disconnected,
                                        ConnectionState::Connecting, ConnectionState::Connected}));
    CHECK_SAME(h.recorder.updates().back().quality, DataQuality::Good);
}

FINS_TEST(OmronFinsSource, OpenAndFactoryFailuresAreReportedAndRetried)
{
    Harness h;
    h.device.fail_next_opens(2);
    h.start(config_with({point("a", 100)}));
    for (std::size_t cycle = 1; cycle <= 2; ++cycle) {
        REQUIRE(h.wait_cycles(cycle));
        CHECK(h.recorder.updates().empty()); // nothing is read without an open socket
        h.next_cycle();
    }
    REQUIRE(h.wait_cycles(3));
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{
                                        ConnectionState::Connecting, ConnectionState::Disconnected,
                                        ConnectionState::Connecting, ConnectionState::Disconnected,
                                        ConnectionState::Connecting, ConnectionState::Connected}));
    CHECK_EQ(h.recorder.updates().size(), 1U);

    SourceRecorder recorder;
    const auto clock = std::make_shared<ManualClock>();
    const auto config = config_with({point("a", 100)});
    OmronFinsSource failing(
        config, []() -> std::unique_ptr<IFinsClient> { throw std::runtime_error("no memory"); },
        test_options(), clock);
    failing.start(items_for(config), recorder.callbacks());
    REQUIRE(clock->wait_for_waits(1));
    REQUIRE(!recorder.statuses().empty());
    CHECK_SAME(recorder.statuses()[0].state, ConnectionState::Disconnected);
    CHECK_SAME(recorder.statuses()[0].detail, std::string{"client_error: no memory"});
}

FINS_TEST(OmronFinsSource, ConsecutiveFailedCyclesBackOff)
{
    Harness h;
    auto options = test_options();
    options.retry.failed_cycles_before_backoff = 2;
    options.retry.backoff_initial = 4000ms;
    options.retry.backoff_max = 16'000ms;
    h.device.set_unreachable(true);
    h.start(config_with({point("a", 100)}), options);
    for (std::size_t cycle = 1; cycle <= 4; ++cycle) {
        REQUIRE(h.wait_cycles(cycle));
        h.next_cycle();
    }
    REQUIRE(h.wait_cycles(5));
    h.device.set_unreachable(false);
    h.next_cycle();
    REQUIRE(h.wait_cycles(6));
    // 1 failure: grid; 2: 4 s; 3: 8 s; 4: 16 s; 5: capped 16 s; then success: back on the grid.
    const auto t0 = ManualClock::start();
    CHECK_SAME(h.clock->deadlines(), (std::vector{t0 + 1000ms, t0 + 5000ms, t0 + 13'000ms,
                                                  t0 + 29'000ms, t0 + 45'000ms, t0 + 46'000ms}));
    CHECK_SAME(h.recorder.states().back(), ConnectionState::Connected);
}

// ---- Reopen after unanswered cycles (a PLC that moved to another address behind its host name)

FINS_TEST(OmronFinsSource, UnansweredCyclesReopenTheClientUntilThePlcAnswers)
{
    // FinsUdpClient::open() resolves the host name: once the PLC has not answered for
    // reopen_after_unanswered_cycles cycles, every further cycle starts with a new socket until
    // the PLC answers again.
    Harness h;
    auto options = test_options();
    options.reopen_after_unanswered_cycles = 2;
    h.device.set_unreachable(true);
    h.start(config_with({point("a", 100)}), options);
    REQUIRE(h.wait_cycles(1));
    for (std::size_t cycle = 2; cycle <= 4; ++cycle) {
        h.next_cycle();
        REQUIRE(h.wait_cycles(cycle));
    }
    // Cycles 1 and 2 use the first socket; cycles 3 and 4 each start with a reopen.
    CHECK_EQ(h.device.opens(), 3);
    CHECK_EQ(h.device.closes(), 2);
    h.device.set_unreachable(false);
    h.next_cycle();
    REQUIRE(h.wait_cycles(5)); // reopened once more, and the PLC answers
    h.next_cycle();
    REQUIRE(h.wait_cycles(6)); // the PLC answered in the previous cycle: no reopen
    CHECK_EQ(h.device.opens(), 4);
    CHECK_EQ(h.device.closes(), 3);
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{
                                        ConnectionState::Connecting, ConnectionState::Disconnected,
                                        ConnectionState::Connecting, ConnectionState::Disconnected,
                                        ConnectionState::Connecting, ConnectionState::Disconnected,
                                        ConnectionState::Connecting, ConnectionState::Connected}));
    CHECK_SAME(h.recorder.updates().back().quality, DataQuality::Good);
}

FINS_TEST(OmronFinsSource, AnyAnswerResetsTheUnansweredCountAndEndCodesNeverReopen)
{
    // End codes are answers from the PLC at its current address: however many failed cycles they
    // cause, the socket is kept. An answer also restarts the count of unanswered cycles.
    Harness h;
    auto options = test_options();
    options.reopen_after_unanswered_cycles = 2;
    h.device.set_unreachable(true);
    h.start(config_with({point("a", 100)}), options); // cycle 1: unanswered (1)
    REQUIRE(h.wait_cycles(1));
    h.device.set_unreachable(false);
    for (std::size_t cycle = 2; cycle <= 5; ++cycle) { // cycles 2-5: end codes, answered
        h.device.push_fault(FinsErrorKind::EndCode, 0x1103);
        h.next_cycle();
        REQUIRE(h.wait_cycles(cycle));
    }
    h.device.set_unreachable(true);
    h.next_cycle();
    REQUIRE(h.wait_cycles(6)); // unanswered (1)
    CHECK_EQ(h.device.opens(), 1);
    h.next_cycle();
    REQUIRE(h.wait_cycles(7)); // unanswered (2)
    CHECK_EQ(h.device.opens(), 1);
    h.next_cycle();
    REQUIRE(h.wait_cycles(8)); // reopened first
    CHECK_EQ(h.device.opens(), 2);
}

FINS_TEST(OmronFinsSource, ReopenAfterUnansweredCyclesCanBeDisabled)
{
    Harness h;
    auto options = test_options();
    options.reopen_after_unanswered_cycles = 0;
    h.device.set_unreachable(true);
    h.start(config_with({point("a", 100)}), options);
    REQUIRE(h.wait_cycles(1));
    for (std::size_t cycle = 2; cycle <= 6; ++cycle) {
        h.next_cycle();
        REQUIRE(h.wait_cycles(cycle));
    }
    CHECK_EQ(h.device.opens(), 1);
    CHECK_EQ(h.device.closes(), 0);
    CHECK_SAME(h.recorder.states(), (std::vector<ConnectionState>{ConnectionState::Connecting,
                                                                  ConnectionState::Disconnected}));
}

FINS_TEST(OmronFinsSource, FailedReopenIsReportedAndRetriedNextCycle)
{
    // E.g. the host name does not resolve while the PLC is being replaced.
    Harness h;
    auto options = test_options();
    options.reopen_after_unanswered_cycles = 1;
    h.device.set_unreachable(true);
    h.start(config_with({point("a", 100)}), options);
    REQUIRE(h.wait_cycles(1)); // unanswered
    const auto requests_before = h.device.requests().size();
    h.device.fail_next_opens(1);
    h.next_cycle();
    REQUIRE(h.wait_cycles(2)); // reopen fails: nothing is sent
    CHECK_EQ(h.device.requests().size(), requests_before);
    const auto statuses = h.recorder.statuses();
    REQUIRE(statuses.size() == 4);
    CHECK_SAME(statuses[2].state, ConnectionState::Connecting);
    CHECK_SAME(statuses[3].state, ConnectionState::Disconnected);
    CHECK_SAME(statuses[3].detail, std::string{"socket_error: fake open failure"});
    h.device.set_unreachable(false);
    h.next_cycle();
    REQUIRE(h.wait_cycles(3)); // opened again, the PLC answers
    CHECK_EQ(h.device.opens(), 3);
    CHECK_SAME(h.recorder.states().back(), ConnectionState::Connected);
    CHECK_SAME(h.recorder.updates().back().quality, DataQuality::Good);
}

FINS_TEST(OmronFinsSource, PartialFailureIsNotAFailedCycle)
{
    // Every cycle one block reports an end code while the other succeeds: no backoff.
    Harness h;
    auto options = test_options();
    options.retry.failed_cycles_before_backoff = 1;
    h.start(config_with({point("a", 100), point("b", 200)}), options);
    REQUIRE(h.wait_cycles(1));
    for (std::size_t cycle = 2; cycle <= 3; ++cycle) {
        h.device.push_fault(FinsErrorKind::EndCode, 0x0040);
        h.next_cycle();
        REQUIRE(h.wait_cycles(cycle));
    }
    const auto t0 = ManualClock::start();
    CHECK_SAME(h.clock->deadlines(), (std::vector{t0 + 1000ms, t0 + 2000ms, t0 + 3000ms}));
}

// ---- Over real UDP
// -------------------------------------------------------------------------------

FINS_TEST(OmronFinsSource, PollsAFakePlcOverUdp)
{
    using ieg::fins::testing::Bytes;
    std::mutex memory_mutex;
    std::map<std::uint16_t, std::uint16_t> memory{{29'001, 0x1234}, {29'002, 0xABCD}};
    const ieg::fins::testing::FakeFinsPeer peer([&](const Bytes& request) {
        const auto start = static_cast<std::uint16_t>((request[13] << 8U) | request[14]);
        const auto count = static_cast<std::uint16_t>((request[16] << 8U) | request[17]);
        std::vector<std::uint16_t> words;
        {
            const std::lock_guard lock(memory_mutex);
            for (std::uint16_t i = 0; i < count; ++i) {
                const auto found = memory.find(static_cast<std::uint16_t>(start + i));
                words.push_back(found == memory.end() ? 0 : found->second);
            }
        }
        return std::vector<ieg::fins::testing::PeerReply>{
            {.bytes = ieg::fins::testing::make_response(request, 0x0000,
                                                        ieg::fins::testing::word_bytes(words))}};
    });
    auto config = config_with({point("a", 29'001), point("b", 29'002, DmDataType::Int16)});
    config.client.port = peer.port();
    config.client.timeout = 200ms;
    config.poll_interval = 200ms;
    SourceRecorder recorder;
    OmronFinsSource source(config, test_options()); // real FinsUdpClient, steady clock
    source.start(items_for(config), recorder.callbacks());
    REQUIRE(recorder.wait_for_updates(4)); // two cycles
    source.stop();
    const auto updates = recorder.updates();
    CHECK_SAME(updates[0].value, std::optional<TelemetryValue>{std::uint64_t{0x1234}});
    CHECK_SAME(updates[1].value, std::optional<TelemetryValue>{std::int64_t{as_int16(0xABCD)}});
    CHECK_SAME(updates[2].quality, DataQuality::Good);
    const auto requests = peer.requests();
    REQUIRE(requests.size() >= 2);
    CHECK_EQ(requests[0].size(), kDmReadRequestSize); // one block D29001..D29002
    CHECK_EQ(requests[0][17], 2);
    CHECK(requests[0][9] != requests[1][9]); // a new SID per request
}

// FinsUdpClient that counts open() calls: the real socket path, observable.
class CountingUdpClient final : public IFinsClient
{
public:
    CountingUdpClient(FinsUdpClientOptions options, std::atomic<int>& opens)
        : inner_(std::move(options)), opens_(opens)
    {}

    [[nodiscard]] OpenResult open() override
    {
        ++opens_;
        return inner_.open();
    }
    [[nodiscard]] bool is_open() const noexcept override { return inner_.is_open(); }
    [[nodiscard]] DmReadResult read_dm_words(std::uint16_t start,
                                             std::span<std::uint16_t> out) override
    {
        return inner_.read_dm_words(start, out);
    }
    void close() noexcept override { inner_.close(); }

private:
    FinsUdpClient inner_;
    std::atomic<int>& opens_;
};

FINS_TEST(OmronFinsSource, ReopensTheUdpSocketAfterUnansweredCyclesAndRecovers)
{
    using ieg::fins::testing::Bytes;
    std::atomic<int> received{0};
    // Silent for the first cycle (the request and its immediate retry), then answering.
    const ieg::fins::testing::FakeFinsPeer peer([&](const Bytes& request) {
        if (++received <= 2) {
            return std::vector<ieg::fins::testing::PeerReply>{};
        }
        return std::vector<ieg::fins::testing::PeerReply>{
            {.bytes = ieg::fins::testing::make_response(request, 0x0000,
                                                        ieg::fins::testing::word_bytes({0x2A}))}};
    });
    auto config = config_with({point("a", 29'001)});
    config.client.port = peer.port();
    config.client.timeout = 200ms;
    config.poll_interval = 300ms;
    auto options = test_options();
    options.reopen_after_unanswered_cycles = 1;
    std::atomic<int> opens{0};
    SourceRecorder recorder;
    OmronFinsSource source(
        config,
        [&]() -> std::unique_ptr<IFinsClient> {
            return std::make_unique<CountingUdpClient>(config.client, opens);
        },
        options); // steady clock
    source.start(items_for(config), recorder.callbacks());
    REQUIRE(recorder.wait_for_updates(2)); // the failed cycle's update, then a value
    source.stop();
    const auto updates = recorder.updates();
    CHECK_SAME(updates[0].diagnostic, std::string{"timeout"});
    CHECK_SAME(updates[1].value, std::optional<TelemetryValue>{std::uint64_t{0x2A}});
    // The first socket (request and retry, unanswered), then the reopened one that got the answer.
    CHECK(opens.load() >= 2);
    const auto ports = peer.request_source_ports();
    REQUIRE(ports.size() >= 3);
    CHECK_EQ(ports[0], ports[1]);
}

} // namespace

FINS_TEST_MAIN()
