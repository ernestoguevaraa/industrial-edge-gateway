// MitsubishiSlmpSource: lifecycle, polling and grouping, decoding, error handling, connection
// control (reconnects), status, backoff. Most cases use a fake PLC and a manual clock; two poll a
// fake PLC over real TCP.

#include "ieg/slmp/mitsubishi_slmp_source.hpp"
#include "slmp/fake_slmp_server.hpp"
#include "slmp/slmp_source_test_support.hpp"
#include "slmp/slmp_test_harness.hpp"

#include <bit>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace ieg::slmp;
using namespace std::chrono_literals;
using ieg::acquisition::ConnectionState;
using ieg::acquisition::Item;
using ieg::acquisition::Update;
using ieg::domain::DataQuality;
using ieg::domain::TelemetryValue;
using ieg::slmp::testing::fake_error;
using ieg::slmp::testing::FakeSlmpDevice;
using ieg::slmp::testing::ManualClock;
using ieg::slmp::testing::SourceRecorder;
using Request = FakeSlmpDevice::Request;
using States = std::vector<ConnectionState>;

constexpr auto kConnecting = ConnectionState::Connecting;
constexpr auto kConnected = ConnectionState::Connected;
constexpr auto kDisconnected = ConnectionState::Disconnected;

SlmpPointConfig point(std::string locator, std::uint32_t address, DataType type = DataType::UInt16)
{
    return SlmpPointConfig{
        .locator = std::move(locator),
        .point = RegisterPoint{.address = address,
                               .type = type,
                               .word_order = word_width(type) == 2
                                                 ? std::optional{WordOrder::HighWordFirst}
                                                 : std::nullopt,
                               .bit = std::nullopt,
                               .scale = std::nullopt}};
}

SlmpPointConfig bit_point(std::string locator, std::uint32_t address, std::uint8_t bit)
{
    auto configured = point(std::move(locator), address, DataType::Bool);
    configured.point.bit = bit;
    return configured;
}

SlmpSourceConfig config_with(std::vector<SlmpPointConfig> points)
{
    SlmpTcpClientOptions client;
    client.host = "127.0.0.1";
    client.port = 5000;
    client.timeout = 500ms;
    return SlmpSourceConfig{.source_id = "plc-1",
                            .client = client,
                            .poll_interval = 1000ms,
                            .points = std::move(points)};
}

// Deterministic options: no retry pause (no clock wait), no jitter.
SlmpSourceOptions test_options()
{
    SlmpSourceOptions options;
    options.retry.retry_delay = 0ms;
    options.backoff_jitter = 0.0;
    options.jitter_seed = 1;
    return options;
}

// One item per configured point, IDs 1, 2, ... in configuration order.
std::vector<Item> items_for(const SlmpSourceConfig& config)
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
    FakeSlmpDevice device;
    std::shared_ptr<ManualClock> clock = std::make_shared<ManualClock>();
    SourceRecorder recorder;
    std::unique_ptr<MitsubishiSlmpSource> source;

    void start(const SlmpSourceConfig& config, const SlmpSourceOptions& options = test_options(),
               std::optional<std::vector<Item>> items = std::nullopt)
    {
        source = std::make_unique<MitsubishiSlmpSource>(
            config, [this] { return device.make_client(); }, options, clock);
        source->start(items ? *items : items_for(config), recorder.callbacks());
    }

    // Waits until the worker blocks for the `waits`-th time (the end of a cycle, or a retry
    // pause).
    bool wait_cycles(std::size_t waits) { return clock->wait_for_waits(waits); }

    void next_cycle() { clock->advance_to_deadline(); }
};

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

bool rejects(const SlmpSourceConfig& config, const SlmpSourceOptions& options = test_options())
{
    try {
        const MitsubishiSlmpSource source(
            config, [] { return std::unique_ptr<ISlmpClient>{}; }, options,
            std::make_shared<ManualClock>());
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

// ---- Construction and lifecycle ----------------------------------------------------------------

SLMP_TEST(MitsubishiSlmpSource, RejectsInvalidConfiguration)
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
    c = config_with({point("a", 100, DataType::Bool)}); // bool without bit
    CHECK(rejects(c));
    c = config_with({point("a", 7999, DataType::UInt32)}); // beyond the default D0..D7999
    CHECK(rejects(c));
    c = config_with({point("a", 7999, DataType::UInt32)});
    c.client.limits.d_area_words = 12'288; // a larger configured D range accepts it
    CHECK(!rejects(c));
    c = base;
    c.client.limits.d_area_words = 100; // D100 outside a smaller configured range
    CHECK(rejects(c));
    c = base;
    c.poll_interval = 0ms;
    CHECK(rejects(c));
    c = base;
    c.client.timeout = 1001ms; // longer than the poll interval
    CHECK(rejects(c));
    c = base;
    c.client.port = 0; // invalid client options: the port must be configured
    CHECK(rejects(c));
    auto options = test_options();
    options.retry.max_attempts = 0;
    CHECK(rejects(base, options));
    options = test_options();
    options.backoff_jitter = 1.0;
    CHECK(rejects(base, options));

    // Every problem is listed in one message.
    c = config_with({point("x", 100, DataType::Float32)});
    c.points[0].point.word_order.reset(); // float32 without word order
    c.source_id.clear();
    try {
        const MitsubishiSlmpSource source(c, [] { return std::unique_ptr<ISlmpClient>{}; });
        CHECK(false);
    } catch (const std::invalid_argument& error) {
        const std::string message = error.what();
        CHECK(contains(message, "source_id"));
        CHECK(contains(message, "invalid_word_order"));
    }
}

SLMP_TEST(MitsubishiSlmpSource, StartValidatesTheRequestWithoutConsumingTheSingleStart)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("b", 101)});
    h.source = std::make_unique<MitsubishiSlmpSource>(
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

SLMP_TEST(MitsubishiSlmpSource, StopBeforeStartAndStopIsFinal)
{
    Harness h;
    const auto config = config_with({point("a", 100)});
    h.source = std::make_unique<MitsubishiSlmpSource>(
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
    CHECK_EQ(running.device.closes(), 1);                   // the connection is closed
}

// ---- Polling, grouping and decoding ------------------------------------------------------------

SLMP_TEST(MitsubishiSlmpSource, PollsGroupedBlocksAndDecodesEveryType)
{
    Harness h;
    auto scaled = point("scaled", 104);
    scaled.point.scale = 0.1;
    auto low_first = point("u32", 200, DataType::UInt32);
    low_first.point.word_order = WordOrder::LowWordFirst;
    const auto config = config_with({point("u16", 100), point("i16", 101, DataType::Int16),
                                     point("f32", 102, DataType::Float32), scaled,
                                     bit_point("flag", 110, 3), low_first});
    h.device.set_words(100, {0xFFFE, 0xFFFE, 0x4049, 0x0FDB, 1234});
    h.device.set_words(110, {0x0008});
    h.device.set_words(200, {0x0002, 0x0001}); // low word first: 0x00010002
    h.start(config);
    REQUIRE(h.wait_cycles(1));

    // D100..D104 in one read, D110 and D200..D201 separately (no gap bridging by default).
    CHECK_SAME(h.device.requests(), (std::vector<Request>{{.start = 100, .count = 5},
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
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kConnected}));

    // The next cycle starts one poll interval later, on the same connection.
    CHECK_SAME(h.clock->deadlines(), std::vector{ManualClock::start() + 1000ms});
    h.device.set_words(100, {7});
    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    CHECK_EQ(h.device.requests().size(), 6U);
    CHECK_SAME(last_value(h.recorder.updates(), 1),
               std::optional<TelemetryValue>{std::uint64_t{7}});
    CHECK_EQ(h.recorder.states().size(), 2U); // no repeated Connected
    CHECK_EQ(h.device.opens(), 1);            // the connection is kept across cycles
    CHECK_SAME(h.clock->deadlines().back(), ManualClock::start() + 2000ms);
}

SLMP_TEST(MitsubishiSlmpSource, GapBridgingAndWordLimitShapeTheRequests)
{
    const auto config_points = std::vector{point("a", 100), point("b", 104), point("c", 200)};
    {
        Harness h;
        auto options = test_options();
        options.max_gap_words = 3;
        h.start(config_with(config_points), options);
        REQUIRE(h.wait_cycles(1));
        CHECK_SAME(h.device.requests(),
                   (std::vector<Request>{{.start = 100, .count = 5}, {.start = 200, .count = 1}}));
    }
    {
        Harness h;
        auto config = config_with({point("a", 0), point("b", 1), point("c", 2), point("d", 3)});
        config.client.limits.max_words_per_read = 3;
        h.start(config);
        REQUIRE(h.wait_cycles(1));
        CHECK_SAME(h.device.requests(),
                   (std::vector<Request>{{.start = 0, .count = 3}, {.start = 3, .count = 1}}));
    }
}

SLMP_TEST(MitsubishiSlmpSource, ReadsAddressesBeyondSixteenBits)
{
    Harness h;
    auto config = config_with({point("far", 100'000, DataType::Int32)});
    config.client.limits.d_area_words = 200'000;
    h.device.set_words(100'000, {0xFFFF, 0xFFFE});
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    CHECK_SAME(h.device.requests(), (std::vector<Request>{{.start = 100'000, .count = 2}}));
    CHECK_SAME(last_value(h.recorder.updates(), 1),
               std::optional<TelemetryValue>{std::int64_t{-2}});
}

SLMP_TEST(MitsubishiSlmpSource, OnlyRequestedItemsAreRead)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("b", 101), point("c", 300)});
    h.start(config, test_options(), std::vector{Item{.id = 42, .locator = "c"}});
    REQUIRE(h.wait_cycles(1));
    CHECK_SAME(h.device.requests(), (std::vector<Request>{{.start = 300, .count = 1}}));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 1);
    CHECK_EQ(updates[0].item_id, 42U);
}

SLMP_TEST(MitsubishiSlmpSource, DecodingFailuresArePerPoint)
{
    Harness h;
    const auto config = config_with({point("ok", 100), point("nan", 101, DataType::Float32)});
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

// ---- PLC-reported failures ---------------------------------------------------------------------

SLMP_TEST(MitsubishiSlmpSource, EndCodeMarksOnlyItsBlockBadAndKeepsTheConnection)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("b", 101), point("c", 200)});
    h.device.set_words(200, {9});
    h.device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC051)); // first block D100..D101
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    CHECK_SAME(h.device.requests(),
               (std::vector<Request>{{.start = 100, .count = 2}, {.start = 200, .count = 1}}));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 3);
    for (const auto& update : {updates[0], updates[1]}) {
        CHECK_SAME(update.quality, DataQuality::Bad);
        CHECK(!update.value.has_value());
        CHECK_SAME(update.native_status, std::optional<std::uint32_t>{0xC051});
        CHECK_SAME(update.diagnostic, std::string{"slmp_end_code_0xC051"});
    }
    CHECK_SAME(updates[2].quality, DataQuality::Good);
    // The PLC answered: Connected, never Disconnected, no reconnect.
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kConnected}));
    CHECK_EQ(h.device.opens(), 1);
    CHECK_EQ(h.device.drops(), 0);
}

SLMP_TEST(MitsubishiSlmpSource, ListedEndCodeIsRepeatedAfterAPauseOnTheInjectedClock)
{
    Harness h;
    auto options = test_options();
    options.retry.retry_delay = 100ms;
    options.retry.retryable_end_codes = {{.mask = 0xFFFF, .value = 0xC059}};
    h.device.set_words(100, {4});
    h.device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC059));
    h.start(config_with({point("a", 100)}), options);
    REQUIRE(h.wait_cycles(1)); // the retry pause
    CHECK_SAME(h.clock->deadlines(), std::vector{ManualClock::start() + 100ms});
    CHECK_EQ(h.device.requests().size(), 1U);
    h.next_cycle();
    REQUIRE(h.wait_cycles(2)); // the poll wait after the successful repetition
    CHECK_EQ(h.device.requests().size(), 2U);
    CHECK_SAME(h.recorder.updates().back().value, std::optional<TelemetryValue>{std::uint64_t{4}});
    // The next cycle stays on the poll grid (1000 ms), not 1000 ms after the pause.
    CHECK_SAME(h.clock->deadlines(),
               (std::vector{ManualClock::start() + 100ms, ManualClock::start() + 1000ms}));
}

// ---- Connection control ------------------------------------------------------------------------

SLMP_TEST(MitsubishiSlmpSource, TimeoutEndsTheCycleAndReconnectsAtTheNextOne)
{
    Harness h;
    const auto config = config_with({point("a", 100), point("c", 200)});
    h.device.set_words(100, {1});
    h.device.push_fault(fake_error(SlmpErrorKind::Timeout));
    h.start(config);
    REQUIRE(h.wait_cycles(1));
    // Not repeated at once over TCP; the second block is not attempted.
    CHECK_SAME(h.device.requests(), (std::vector<Request>{{.start = 100, .count = 1}}));
    auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 2);
    for (const auto& update : updates) {
        CHECK_SAME(update.quality, DataQuality::Bad);
        CHECK_SAME(update.diagnostic, std::string{"timeout"});
        CHECK(!update.native_status.has_value());
    }
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kDisconnected}));
    CHECK(contains(h.recorder.statuses().back().detail, "timeout"));
    CHECK_EQ(h.device.drops(), 1);

    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    updates = h.recorder.updates();
    REQUIRE(updates.size() == 4);
    CHECK_SAME(updates[2].quality, DataQuality::Good);
    CHECK_SAME(updates[3].quality, DataQuality::Good);
    CHECK_EQ(h.device.opens(), 2); // reconnected by the source at the start of the cycle
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kDisconnected, kConnecting, kConnected}));
}

SLMP_TEST(MitsubishiSlmpSource, MalformedResponseAndMidRequestCloseEndTheCycle)
{
    for (const auto kind : {SlmpErrorKind::MalformedResponse, SlmpErrorKind::ConnectionClosed,
                            SlmpErrorKind::ReceiveFailed}) {
        Harness h;
        h.device.push_fault(fake_error(kind)); // request_sent: the PLC may have seen it
        h.start(config_with({point("a", 100), point("b", 200)}));
        REQUIRE(h.wait_cycles(1));
        CHECK_EQ(h.device.requests().size(), 1U);
        const auto updates = h.recorder.updates();
        REQUIRE(updates.size() == 2);
        CHECK_SAME(updates[1].diagnostic, std::string{to_string(kind)});
        CHECK_SAME(h.recorder.states(), (States{kConnecting, kDisconnected}));
        h.next_cycle();
        REQUIRE(h.wait_cycles(2));
        CHECK_EQ(h.device.opens(), 2);
        CHECK_SAME(h.recorder.updates().back().quality, DataQuality::Good);
    }
}

SLMP_TEST(MitsubishiSlmpSource, StaleConnectionIsReopenedWithinTheCycleWithoutDataLoss)
{
    Harness h;
    h.device.set_words(100, {11});
    h.device.set_words(200, {22});
    h.start(config_with({point("a", 100), point("b", 200)}));
    REQUIRE(h.wait_cycles(1));

    // The PLC closed the connection while idle (e.g. its alive-check timeout).
    h.device.push_idle_close();
    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 4);
    for (const auto& update : updates) {
        CHECK_SAME(update.quality, DataQuality::Good);
    }
    CHECK_EQ(h.device.opens(), 2);
    CHECK_EQ(h.device.requests().size(), 5U); // 2 + (stale, repeated, second block)
    const auto statuses = h.recorder.statuses();
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kConnected, kConnecting, kConnected}));
    REQUIRE(statuses.size() == 4);
    CHECK(contains(statuses[2].detail, "reconnecting after connection_closed"));
    // A successful cycle: no backoff, the grid is kept.
    CHECK_SAME(h.clock->deadlines().back(), ManualClock::start() + 2000ms);
}

SLMP_TEST(MitsubishiSlmpSource, FailedImmediateReconnectEndsTheCycle)
{
    Harness h;
    h.start(config_with({point("a", 100), point("b", 200)}));
    REQUIRE(h.wait_cycles(1));
    h.device.push_idle_close();
    h.device.fail_next_opens(1);
    h.next_cycle();
    REQUIRE(h.wait_cycles(2));
    const auto updates = h.recorder.updates();
    REQUIRE(updates.size() == 4);
    CHECK_SAME(updates[2].diagnostic, std::string{"connect_failed"});
    CHECK_SAME(updates[3].diagnostic, std::string{"connect_failed"});
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kConnected, kConnecting, kDisconnected}));

    h.next_cycle();
    REQUIRE(h.wait_cycles(3));
    CHECK_EQ(h.device.opens(), 3);
    CHECK_SAME(h.recorder.states().back(), kConnected);
}

SLMP_TEST(MitsubishiSlmpSource, ConnectAndFactoryFailuresAreReportedAndRetried)
{
    Harness h;
    h.device.fail_next_opens(2);
    h.start(config_with({point("a", 100)}));
    for (std::size_t cycle = 1; cycle <= 2; ++cycle) {
        REQUIRE(h.wait_cycles(cycle));
        CHECK(h.recorder.updates().empty()); // nothing is read without a connection
        h.next_cycle();
    }
    REQUIRE(h.wait_cycles(3));
    CHECK_SAME(h.recorder.states(), (States{kConnecting, kDisconnected, kConnecting, kDisconnected,
                                            kConnecting, kConnected}));
    CHECK(contains(h.recorder.statuses()[1].detail, "connect_failed"));
    CHECK_EQ(h.recorder.updates().size(), 1U);

    SourceRecorder recorder;
    const auto clock = std::make_shared<ManualClock>();
    const auto config = config_with({point("a", 100)});
    MitsubishiSlmpSource failing(
        config, []() -> std::unique_ptr<ISlmpClient> { throw std::runtime_error("no memory"); },
        test_options(), clock);
    failing.start(items_for(config), recorder.callbacks());
    REQUIRE(clock->wait_for_waits(1));
    REQUIRE(!recorder.statuses().empty());
    CHECK_SAME(recorder.statuses()[0].state, kDisconnected);
    CHECK_SAME(recorder.statuses()[0].detail, std::string{"client_error: no memory"});
}

SLMP_TEST(MitsubishiSlmpSource, ConsecutiveFailedCyclesBackOffTheReconnects)
{
    Harness h;
    auto options = test_options();
    options.retry.failed_cycles_before_backoff = 2;
    options.retry.backoff_initial = 4000ms;
    options.retry.backoff_max = 16'000ms;
    h.device.fail_next_opens(5); // the PLC refuses connections
    h.start(config_with({point("a", 100)}), options);
    for (std::size_t cycle = 1; cycle <= 5; ++cycle) {
        REQUIRE(h.wait_cycles(cycle));
        h.next_cycle();
    }
    REQUIRE(h.wait_cycles(6));
    // 1 failure: grid; 2: 4 s; 3: 8 s; 4: 16 s; 5: capped 16 s; then success: back on the grid.
    const auto t0 = ManualClock::start();
    CHECK_SAME(h.clock->deadlines(), (std::vector{t0 + 1000ms, t0 + 5000ms, t0 + 13'000ms,
                                                  t0 + 29'000ms, t0 + 45'000ms, t0 + 46'000ms}));
    CHECK_EQ(h.device.opens(), 6);
    CHECK_SAME(h.recorder.states().back(), kConnected);
}

SLMP_TEST(MitsubishiSlmpSource, JitterShortensBackoffButNeverBelowThePollInterval)
{
    Harness h;
    auto options = test_options();
    options.retry.failed_cycles_before_backoff = 1;
    options.retry.backoff_initial = 4000ms;
    options.backoff_jitter = 0.5;
    h.device.set_unreachable(true);
    h.start(config_with({point("a", 100)}), options);
    REQUIRE(h.wait_cycles(1));
    const auto delay = h.clock->deadlines()[0] - ManualClock::start();
    CHECK(delay >= 2000ms);
    CHECK(delay <= 4000ms);

    // A jittered backoff just above the poll interval is floored at the poll interval.
    Harness floor;
    options.retry.backoff_initial = 1500ms;
    options.retry.backoff_max = 1500ms;
    floor.device.set_unreachable(true);
    floor.start(config_with({point("a", 100)}), options);
    for (std::size_t cycle = 1; cycle <= 10; ++cycle) {
        REQUIRE(floor.wait_cycles(cycle));
        floor.next_cycle();
    }
    auto previous = ManualClock::start();
    for (const auto deadline : floor.clock->deadlines()) {
        CHECK(deadline - previous >= 1000ms);
        CHECK(deadline - previous <= 1500ms);
        previous = deadline;
    }
}

SLMP_TEST(MitsubishiSlmpSource, PartialFailureIsNotAFailedCycle)
{
    // Every cycle one block reports an end code while the other succeeds: no backoff.
    Harness h;
    auto options = test_options();
    options.retry.failed_cycles_before_backoff = 1;
    h.start(config_with({point("a", 100), point("b", 200)}), options);
    REQUIRE(h.wait_cycles(1));
    for (std::size_t cycle = 2; cycle <= 3; ++cycle) {
        h.device.push_fault(fake_error(SlmpErrorKind::EndCode, 0xC051));
        h.next_cycle();
        REQUIRE(h.wait_cycles(cycle));
    }
    const auto t0 = ManualClock::start();
    CHECK_SAME(h.clock->deadlines(), (std::vector{t0 + 1000ms, t0 + 2000ms, t0 + 3000ms}));
}

// ---- Over real TCP -----------------------------------------------------------------------------

using ieg::slmp::testing::Bytes;
using ieg::slmp::testing::ServerAction;

// A fake PLC over TCP backed by a small D memory; `close_after_each` makes it close the connection
// after every response (an aggressive idle timeout).
ieg::slmp::testing::ServerHandler
memory_plc(std::mutex& mutex, std::map<std::uint32_t, std::uint16_t>& memory, bool close_after_each)
{
    return [&mutex, &memory, close_after_each](const Bytes& request) {
        const auto start = ieg::slmp::testing::request_head_device(request);
        const auto count = ieg::slmp::testing::request_point_count(request);
        std::vector<std::uint16_t> words;
        {
            const std::lock_guard lock(mutex);
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto found = memory.find(start + i);
                words.push_back(found == memory.end() ? std::uint16_t{0} : found->second);
            }
        }
        return std::vector<ServerAction>{
            {.bytes = ieg::slmp::testing::make_response(request, 0x0000,
                                                        ieg::slmp::testing::word_bytes(words)),
             .delay = 0ms,
             .close_after = close_after_each}};
    };
}

SLMP_TEST(MitsubishiSlmpSource, PollsAFakePlcOverTcpOnOneConnection)
{
    std::mutex mutex;
    std::map<std::uint32_t, std::uint16_t> memory{{1000, 0x1234}, {1001, 0xABCD}};
    const ieg::slmp::testing::FakeSlmpServer server(memory_plc(mutex, memory, false));
    auto config = config_with({point("a", 1000), point("b", 1001, DataType::Int16)});
    config.client.port = server.port();
    config.client.timeout = 100ms;
    config.poll_interval = 100ms;
    SourceRecorder recorder;
    MitsubishiSlmpSource source(config, test_options()); // real SlmpTcpClient, steady clock
    source.start(items_for(config), recorder.callbacks());
    REQUIRE(recorder.wait_for_updates(6)); // three cycles
    source.stop();
    const auto updates = recorder.updates();
    CHECK_SAME(updates[0].value, std::optional<TelemetryValue>{std::uint64_t{0x1234}});
    CHECK_SAME(updates[1].value, std::optional<TelemetryValue>{std::int64_t{as_int16(0xABCD)}});
    for (const auto& update : updates) {
        CHECK_SAME(update.quality, DataQuality::Good);
    }
    const auto requests = server.requests();
    REQUIRE(requests.size() >= 3);
    CHECK_EQ(requests[0].size(), kReadRequestSize); // one block D1000..D1001
    CHECK_EQ(ieg::slmp::testing::request_head_device(requests[0]), 1000U);
    CHECK_EQ(ieg::slmp::testing::request_point_count(requests[0]), 2);
    CHECK_EQ(server.connections(), 1U); // the connection is kept across cycles
    CHECK_SAME(recorder.states(), (States{kConnecting, kConnected}));
}

SLMP_TEST(MitsubishiSlmpSource, RecoversFromAPlcThatClosesIdleConnections)
{
    std::mutex mutex;
    std::map<std::uint32_t, std::uint16_t> memory{{10, 77}};
    const ieg::slmp::testing::FakeSlmpServer server(memory_plc(mutex, memory, true));
    auto config = config_with({point("a", 10)});
    config.client.port = server.port();
    config.client.timeout = 100ms;
    config.poll_interval = 100ms;
    SourceRecorder recorder;
    MitsubishiSlmpSource source(config, test_options());
    source.start(items_for(config), recorder.callbacks());
    REQUIRE(recorder.wait_for_updates(4));
    source.stop();
    for (const auto& update : recorder.updates()) {
        CHECK_SAME(update.quality, DataQuality::Good); // no cycle lost to the idle closes
        CHECK_SAME(update.value, std::optional<TelemetryValue>{std::uint64_t{77}});
    }
    CHECK(server.connections() >= 4U);
    for (const auto& status : recorder.statuses()) {
        CHECK(status.state != kDisconnected);
    }
}

} // namespace

SLMP_TEST_MAIN()
