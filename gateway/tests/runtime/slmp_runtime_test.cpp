// Runtime integration of Mitsubishi SLMP (MVP 5): configuration -> MitsubishiSlmpSource mapping,
// item table, make_gateway_runtime(), and end-to-end runs of GatewayRuntime with a real
// MitsubishiSlmpSource polling a fake PLC over TCP on 127.0.0.1.

#include "ieg/config/config_loader.hpp"
#include "ieg/runtime/gateway_runtime.hpp"
#include "ieg/slmp/mitsubishi_slmp_source.hpp"
#include "output/mock_telemetry_publisher.hpp"
#include "runtime/slmp_source_factory.hpp"
#include "runtime/telemetry_mapping.hpp"
#include "slmp/fake_slmp_server.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ieg::runtime {
namespace {

using namespace std::chrono_literals;
using ::testing::_;
using ::testing::ElementsAre;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::SizeIs;

config::SlmpPointConfig slmp_point(std::string tag, std::uint32_t address,
                                   config::SlmpDataType type = config::SlmpDataType::UInt16)
{
    config::SlmpPointConfig point;
    point.asset = "site01.line02.filler01";
    point.tag = std::move(tag);
    point.unit = "degC";
    point.d_address = address;
    point.type = type;
    return point;
}

config::SlmpDeviceConfig slmp_device(std::vector<config::SlmpPointConfig> points)
{
    config::SlmpDeviceConfig device;
    device.source_id = "line2-fx5u";
    device.host = "127.0.0.1";
    device.port = 5000;
    device.poll_interval = 1000ms;
    device.timeout = 500ms;
    device.points = std::move(points);
    return device;
}

config::GatewayConfig slmp_only_config(config::SlmpDeviceConfig device)
{
    config::GatewayConfig config;
    config.mqtt.host = "localhost";
    config.mqtt.port = 1883;
    config.mqtt.topic_prefix = "industrial";
    config.mqtt.client_id = "ieg-unit-test";
    config.slmp.devices = {std::move(device)};
    return config;
}

// ---- Configuration -> SLMP module --------------------------------------------------------------

TEST(SlmpSourceFactory, LocatorIsAssetSlashTag)
{
    EXPECT_EQ(detail::slmp_point_locator(slmp_point("temperature", 1)),
              "site01.line02.filler01/temperature");
}

TEST(SlmpSourceFactory, MapsEveryDeviceField)
{
    auto device = slmp_device({slmp_point("state", 1)});
    device.host = "plc.example";
    device.port = 5007;
    device.route = {.network = 1, .station = 2, .module_io = 0x03E0, .multidrop = 5};
    device.monitoring_timer = 2500ms;
    device.poll_interval = 2000ms;
    device.timeout = 750ms;
    device.connect_timeout = 3000ms;
    device.max_words_per_read = 100;
    device.d_area_words = 200'000;

    const auto source = detail::slmp_source_config_from(device);
    EXPECT_EQ(source.source_id, "line2-fx5u");
    EXPECT_EQ(source.poll_interval, 2000ms);
    EXPECT_EQ(source.client.host, "plc.example");
    EXPECT_EQ(source.client.port, 5007);
    EXPECT_EQ(source.client.route,
              (slmp::SlmpRoute{.network = 1, .station = 2, .module_io = 0x03E0, .multidrop = 5}));
    EXPECT_EQ(source.client.monitoring_timer, 10); // 2500 ms in 250 ms units
    EXPECT_EQ(source.client.timeout, 750ms);
    EXPECT_EQ(source.client.connect_timeout, 3000ms);
    EXPECT_EQ(source.client.limits,
              (slmp::DReadLimits{.max_words_per_read = 100, .d_area_words = 200'000}));
}

TEST(SlmpSourceFactory, MapsEveryPointField)
{
    auto device = slmp_device({});
    device.d_area_words = 200'000;
    auto flag = slmp_point("running", 7, config::SlmpDataType::Bool);
    flag.bit = 15;
    auto volume = slmp_point("fill_volume", 8, config::SlmpDataType::Float32);
    volume.word_order = config::SlmpWordOrder::LowWordFirst;
    volume.scale = 0.5;
    auto count = slmp_point("count", 10, config::SlmpDataType::Int32);
    count.word_order = config::SlmpWordOrder::HighWordFirst;
    device.points = {slmp_point("state", 100'000),
                     slmp_point("signed", 2, config::SlmpDataType::Int16),
                     flag,
                     volume,
                     count,
                     slmp_point("wide", 12, config::SlmpDataType::UInt32)};
    device.points.back().word_order = config::SlmpWordOrder::HighWordFirst;

    const auto source = detail::slmp_source_config_from(device);
    ASSERT_THAT(source.points, SizeIs(6));
    EXPECT_EQ(source.points[0],
              (slmp::SlmpPointConfig{.locator = "site01.line02.filler01/state",
                                     .point = slmp::RegisterPoint{.address = 100'000,
                                                                  .type = slmp::DataType::UInt16,
                                                                  .word_order = std::nullopt,
                                                                  .bit = std::nullopt,
                                                                  .scale = std::nullopt}}));
    EXPECT_EQ(source.points[1].point.type, slmp::DataType::Int16);
    EXPECT_EQ(source.points[2].point.type, slmp::DataType::Bool);
    EXPECT_EQ(source.points[2].point.bit, std::optional<std::uint8_t>{15});
    EXPECT_EQ(source.points[3].point.type, slmp::DataType::Float32);
    EXPECT_EQ(source.points[3].point.word_order, std::optional{slmp::WordOrder::LowWordFirst});
    EXPECT_EQ(source.points[3].point.scale, std::optional{0.5});
    EXPECT_EQ(source.points[4].point.type, slmp::DataType::Int32);
    EXPECT_EQ(source.points[4].point.word_order, std::optional{slmp::WordOrder::HighWordFirst});
    EXPECT_EQ(source.points[5].point.type, slmp::DataType::UInt32);
}

TEST(SlmpSourceFactory, DefaultsMapToTheModuleDefaults)
{
    const auto source = detail::slmp_source_config_from(slmp_device({slmp_point("state", 1)}));
    EXPECT_EQ(source.client.route, slmp::SlmpRoute{});
    EXPECT_EQ(source.client.monitoring_timer, slmp::kDefaultMonitoringTimer); // 1 s = 4 units
    EXPECT_EQ(source.client.limits, slmp::DReadLimits{});                     // 960 / D0..D7999
    EXPECT_EQ(source.client.connect_timeout, 1000ms);
}

// Whether a monitoring timer of `timer` maps to the invalid wire value 0 and the source is
// rejected when it is built.
::testing::AssertionResult timer_rejected_at_build(std::chrono::milliseconds timer)
{
    auto device = slmp_device({slmp_point("state", 1)});
    device.monitoring_timer = timer;
    const auto units = detail::slmp_source_config_from(device).client.monitoring_timer;
    if (units != 0) {
        return ::testing::AssertionFailure() << timer.count() << " ms mapped to " << units;
    }
    try {
        static_cast<void>(detail::make_slmp_source(device));
    } catch (const std::invalid_argument&) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << timer.count() << " ms built a source";
}

TEST(SlmpSourceFactory, MonitoringTimerOutsideTheWireUnitIsRejectedAtBuildTime)
{
    // The loader only accepts multiples of 250 ms; a configuration that bypasses it maps to 0,
    // which the client rejects.
    for (const auto timer : {0ms, 100ms, 16'384'000ms}) {
        EXPECT_TRUE(timer_rejected_at_build(timer));
    }
    auto top = slmp_device({slmp_point("state", 1)});
    top.monitoring_timer = 16'383'750ms;
    EXPECT_EQ(detail::slmp_source_config_from(top).client.monitoring_timer, 65'535);
}

TEST(SlmpSourceFactory, MapsRetrySettingsAndGapBridging)
{
    auto device = slmp_device({slmp_point("state", 1)});
    device.max_attempts = 4;
    device.retry_delay = 0ms;
    device.max_gap_words = 16;
    device.retryable_end_codes = {0xC059, 0x4031};
    const auto options = detail::slmp_source_options_from(device);
    EXPECT_EQ(options.retry.max_attempts, 4);
    EXPECT_EQ(options.retry.retry_delay, 0ms);
    EXPECT_THAT(options.retry.retryable_end_codes,
                ElementsAre(slmp::EndCodeRule{.mask = 0xFFFF, .value = 0xC059},
                            slmp::EndCodeRule{.mask = 0xFFFF, .value = 0x4031}));
    EXPECT_EQ(options.max_gap_words, 16);
    // Not configurable in YAML: the module defaults.
    EXPECT_EQ(options.retry.failed_cycles_before_backoff,
              slmp::RetryPolicy{}.failed_cycles_before_backoff);
    EXPECT_EQ(options.retry.backoff_initial, slmp::RetryPolicy{}.backoff_initial);
    EXPECT_EQ(options.retry.backoff_max, slmp::RetryPolicy{}.backoff_max);
    EXPECT_EQ(options.backoff_jitter, slmp::SlmpSourceOptions{}.backoff_jitter);
}

// Whether `device` builds a MitsubishiSlmpSource with its source ID.
::testing::AssertionResult builds_source(const config::SlmpDeviceConfig& device)
{
    try {
        const auto source = detail::make_slmp_source(device);
        if (source->id() != device.source_id) {
            return ::testing::AssertionFailure() << "unexpected source id " << source->id();
        }
        return ::testing::AssertionSuccess();
    } catch (const std::exception& error) {
        return ::testing::AssertionFailure() << device.source_id << ": " << error.what();
    }
}

TEST(SlmpSourceFactory, EveryDeviceTheLoaderAcceptsBuildsASource)
{
    // The loader's rules and the module's validation agree: no accepted configuration is
    // rejected when the source is built (the example file covers every type and option).
    const auto config = config::load_config_file(IEG_SLMP_EXAMPLE_CONFIG_PATH);
    ASSERT_FALSE(config.slmp.devices.empty());
    for (const auto& device : config.slmp.devices) {
        EXPECT_TRUE(builds_source(device));
    }
    // Edges the loader accepts.
    auto edge = slmp_device({slmp_point("last", 7999)});
    edge.max_words_per_read = 1;
    edge.monitoring_timer = 250ms;
    EXPECT_TRUE(builds_source(edge));
    auto top = slmp_device({slmp_point("top", 16'777'215)});
    top.d_area_words = 16'777'216;
    top.monitoring_timer = 16'383'750ms;
    top.retryable_end_codes = {0xFFFF};
    EXPECT_TRUE(builds_source(top));
}

TEST(SlmpSourceFactory, InvalidDeviceIsRejectedWhenTheSourceIsBuilt)
{
    // Defence in depth for configurations that bypass the loader.
    auto no_port = slmp_device({slmp_point("state", 1)});
    no_port.port = 0;
    EXPECT_THROW(static_cast<void>(detail::make_slmp_source(no_port)), std::invalid_argument);
    auto outside = slmp_device({slmp_point("state", 8000)}); // beyond D0..D7999
    EXPECT_THROW(static_cast<void>(detail::make_slmp_source(outside)), std::invalid_argument);
}

// ---- Item table and runtime factory ------------------------------------------------------------

TEST(SlmpItemTable, AddsOneSourcePerSlmpDeviceAfterFins)
{
    auto config =
        slmp_only_config(slmp_device({slmp_point("temperature", 1), slmp_point("state", 2)}));
    config::FinsDeviceConfig fins;
    fins.source_id = "line1-cj2h";
    fins.host = "cj2h";
    fins.plc = config::FinsNodeAddress{.network = 0, .node = 10, .unit = 0};
    fins.gateway = config::FinsNodeAddress{.network = 0, .node = 20, .unit = 0};
    config::FinsPointConfig fins_point;
    fins_point.asset = "site01.line01.press03";
    fins_point.tag = "pressure";
    fins.points = {fins_point};
    config.fins.devices = {fins};

    const detail::ItemTable table{config};
    ASSERT_THAT(table.sources(), SizeIs(2));
    EXPECT_EQ(table.sources()[0].source_id, "line1-cj2h");
    const auto& slmp = table.sources()[1];
    EXPECT_EQ(slmp.source_id, "line2-fx5u");
    EXPECT_EQ(slmp.protocol, "slmp_tcp");
    EXPECT_EQ(slmp.target, "127.0.0.1:5000");
    EXPECT_EQ(slmp.items, (std::vector<acquisition::Item>{
                              {.id = 0, .locator = "site01.line02.filler01/temperature"},
                              {.id = 1, .locator = "site01.line02.filler01/state"}}));
    const auto* binding = table.find("line2-fx5u", 1);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->tag, "state");
    EXPECT_EQ(binding->unit, "degC");
    EXPECT_EQ(binding->protocol, "slmp_tcp");
    EXPECT_EQ(table.find("line2-fx5u", 2), nullptr);
}

TEST(SlmpMakeGatewayRuntime, BuildsAnSlmpOnlyRuntimeWithoutNetworkActivity)
{
    // Nothing listens on the configured port: building the runtime must not connect.
    const auto runtime =
        make_gateway_runtime(slmp_only_config(slmp_device({slmp_point("temperature", 1)})));
    ASSERT_NE(runtime, nullptr);
    const auto items = runtime->item_diagnostics();
    ASSERT_THAT(items, SizeIs(1));
    EXPECT_EQ(items[0].source_id, "line2-fx5u");
    EXPECT_EQ(items[0].protocol, "slmp_tcp");
    EXPECT_EQ(items[0].locator, "site01.line02.filler01/temperature");
}

TEST(SlmpMakeGatewayRuntime, BuildsTheSlmpExampleFile)
{
    const auto config = config::load_config_file(IEG_SLMP_EXAMPLE_CONFIG_PATH);
    const auto runtime = make_gateway_runtime(config);
    ASSERT_NE(runtime, nullptr);
    EXPECT_THAT(runtime->item_diagnostics(), SizeIs(config.slmp.devices.at(0).points.size()));
}

TEST(SlmpMakeGatewayRuntime, InvalidSlmpDeviceIsAStartupError)
{
    auto device = slmp_device({slmp_point("temperature", 1)});
    device.timeout = 2000ms; // longer than the poll interval; the loader would reject it
    EXPECT_THROW(static_cast<void>(make_gateway_runtime(slmp_only_config(device))), StartupError);
}

// ---- End to end: GatewayRuntime + MitsubishiSlmpSource + fake PLC over TCP ----------------------

// Thread-safe record of the published points.
class Published
{
public:
    void add(const domain::TelemetryPoint& point)
    {
        {
            const std::lock_guard lock(mutex_);
            points_.push_back(point);
        }
        changed_.notify_all();
    }

    bool wait_for(std::size_t count)
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 5s, [&] { return points_.size() >= count; });
    }

    [[nodiscard]] std::vector<domain::TelemetryPoint> points() const
    {
        const std::lock_guard lock(mutex_);
        return points_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<domain::TelemetryPoint> points_;
};

// D memory of the fake PLC: D100 = 1234, D101 = 0xFFFE (-2 as int16), D102..D103 = 1.5f stored
// low word first, everything else 0. D110 (a separate block) answers with end code 0xC051.
std::uint16_t word_at(std::uint32_t address)
{
    const auto float_bits = std::bit_cast<std::uint32_t>(1.5F);
    switch (address) {
    case 100:
        return 1234;
    case 101:
        return 0xFFFE;
    case 102:
        return static_cast<std::uint16_t>(float_bits & 0xFFFFU);
    case 103:
        return static_cast<std::uint16_t>(float_bits >> 16U);
    default:
        return 0;
    }
}

std::vector<slmp::testing::ServerAction> answer(const slmp::testing::Bytes& request,
                                                bool close_after)
{
    const auto start = slmp::testing::request_head_device(request);
    const auto count = slmp::testing::request_point_count(request);
    if (start == 110) {
        return {{.bytes = slmp::testing::make_error_response(request, 0xC051),
                 .delay = 0ms,
                 .close_after = close_after}};
    }
    std::vector<std::uint16_t> words;
    for (std::uint32_t i = 0; i < count; ++i) {
        words.push_back(word_at(start + i));
    }
    return {
        {.bytes = slmp::testing::make_response(request, 0x0000, slmp::testing::word_bytes(words)),
         .delay = 0ms,
         .close_after = close_after}};
}

// What one run of GatewayRuntime + MitsubishiSlmpSource against the fake PLC produced.
struct EndToEndRun
{
    std::vector<domain::TelemetryPoint> points;
    std::vector<ItemDiagnostics> items;
    std::uint64_t no_value{};
    std::size_t connections{};
};

// Runs the runtime with a real MitsubishiSlmpSource (SlmpTcpClient) polling the fake PLC until
// six points (two cycles of the three readable points) were published, then stops it. Points:
// "temperature" D100 uint16 * 0.1, "signed" D101 int16, "volume" D102 float32 low word first,
// "refused" D110 (end code 0xC051). With `close_after_each`, the PLC closes the connection after
// every response (an aggressive idle timeout).
EndToEndRun run_against_fake_plc(bool close_after_each = false)
{
    const slmp::testing::FakeSlmpServer plc(
        [close_after_each](const slmp::testing::Bytes& request) {
            return answer(request, close_after_each);
        });
    auto scaled = slmp_point("temperature", 100);
    scaled.scale = 0.1;
    auto volume = slmp_point("volume", 102, config::SlmpDataType::Float32);
    volume.word_order = config::SlmpWordOrder::LowWordFirst;
    auto device = slmp_device({scaled, slmp_point("signed", 101, config::SlmpDataType::Int16),
                               volume, slmp_point("refused", 110)});
    device.port = plc.port();
    device.poll_interval = 200ms;
    device.timeout = 200ms;
    const auto config = slmp_only_config(device);

    Published published;
    auto publisher = std::make_unique<NiceMock<output::testing::MockTelemetryPublisher>>();
    output::PublisherStatusCallback publisher_status;
    ON_CALL(*publisher, start(_)).WillByDefault(Invoke([&](output::PublisherStatusCallback cb) {
        publisher_status = std::move(cb);
    }));
    ON_CALL(*publisher, publish(_)).WillByDefault(Invoke([&](const domain::TelemetryPoint& point) {
        published.add(point);
        return output::PublishResult::of(output::PublishStatus::Delivered);
    }));
    std::vector<std::unique_ptr<acquisition::IAcquisitionSource>> sources;
    sources.push_back(detail::make_slmp_source(config.slmp.devices[0]));
    GatewayRuntime runtime{
        config, std::move(sources), std::move(publisher),
        RuntimeOptions{.queue_capacity = 1000, .drain_timeout = 1000ms, .report_interval = 60s}};
    runtime.start();
    std::thread([&] { publisher_status({output::PublisherState::Connected, ""}); }).join();
    EXPECT_TRUE(published.wait_for(6));
    runtime.stop();
    return EndToEndRun{.points = published.points(),
                       .items = runtime.item_diagnostics(),
                       .no_value = runtime.stats().no_value,
                       .connections = plc.connections()};
}

TEST(SlmpEndToEnd, PublishesPolledDValuesWithSlmpMetadata)
{
    const auto run = run_against_fake_plc();
    const auto temperature =
        std::ranges::find(run.points, "temperature", &domain::TelemetryPoint::tag);
    ASSERT_NE(temperature, run.points.end());
    EXPECT_EQ(temperature->asset, "site01.line02.filler01");
    EXPECT_EQ(temperature->unit, "degC");
    EXPECT_EQ(temperature->value, domain::TelemetryValue{1234 * 0.1});
    EXPECT_EQ(temperature->quality, domain::DataQuality::Good);
    EXPECT_EQ(temperature->protocol, "slmp_tcp");
    EXPECT_FALSE(temperature->source_timestamp.has_value()); // SLMP device reads carry none
    const auto signed_value = std::ranges::find(run.points, "signed", &domain::TelemetryPoint::tag);
    ASSERT_NE(signed_value, run.points.end());
    EXPECT_EQ(signed_value->value, domain::TelemetryValue{std::int64_t{-2}});
    const auto volume = std::ranges::find(run.points, "volume", &domain::TelemetryPoint::tag);
    ASSERT_NE(volume, run.points.end());
    EXPECT_EQ(volume->value, domain::TelemetryValue{1.5});
    EXPECT_EQ(run.connections, 1U); // one TCP connection kept across the cycles
}

TEST(SlmpEndToEnd, FailedReadsAreCountedWithTheRawEndCodeAndNeverPublished)
{
    const auto run = run_against_fake_plc();
    EXPECT_EQ(std::ranges::count(run.points, "refused", &domain::TelemetryPoint::tag), 0);
    const auto refused = std::ranges::find(run.items, "refused", &ItemDiagnostics::tag);
    ASSERT_NE(refused, run.items.end());
    EXPECT_GE(refused->no_value, 1U);
    EXPECT_EQ(refused->last_no_value_status, std::optional<acquisition::NativeStatusCode>{0xC051});
    EXPECT_EQ(refused->last_no_value_diagnostic, "slmp_end_code_0xC051");
    EXPECT_EQ(refused->protocol, "slmp_tcp");
    EXPECT_EQ(run.no_value, refused->no_value);
}

TEST(SlmpEndToEnd, APlcClosingIdleConnectionsLosesNoData)
{
    const auto run = run_against_fake_plc(true);
    EXPECT_GE(run.connections, 2U); // reconnected by the source
    for (const auto& item : run.items) {
        if (item.tag != "refused") {
            EXPECT_EQ(item.no_value, 0U) << item.tag << ": " << item.last_no_value_diagnostic;
        }
    }
}

} // namespace
} // namespace ieg::runtime
