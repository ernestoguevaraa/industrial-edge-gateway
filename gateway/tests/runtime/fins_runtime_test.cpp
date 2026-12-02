// Runtime integration of Omron FINS/UDP (MVP 4): configuration -> OmronFinsSource mapping, item
// table, make_gateway_runtime(), and an end-to-end run of GatewayRuntime with a real
// OmronFinsSource polling a fake PLC over UDP on 127.0.0.1.

#include "fins/fake_fins_peer.hpp"
#include "ieg/config/config_loader.hpp"
#include "ieg/fins/omron_fins_source.hpp"
#include "ieg/runtime/gateway_runtime.hpp"
#include "output/mock_telemetry_publisher.hpp"
#include "runtime/fins_source_factory.hpp"
#include "runtime/telemetry_mapping.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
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

config::FinsPointConfig fins_point(std::string tag, std::uint16_t address,
                                   config::FinsDataType type = config::FinsDataType::UInt16)
{
    config::FinsPointConfig point;
    point.asset = "site01.line01.press03";
    point.tag = std::move(tag);
    point.unit = "bar";
    point.dm_address = address;
    point.type = type;
    return point;
}

config::FinsDeviceConfig fins_device(std::vector<config::FinsPointConfig> points)
{
    config::FinsDeviceConfig device;
    device.source_id = "line1-cj2h";
    device.host = "127.0.0.1";
    device.port = 9600;
    device.plc = config::FinsNodeAddress{.network = 0, .node = 10, .unit = 0};
    device.gateway = config::FinsNodeAddress{.network = 0, .node = 20, .unit = 0};
    device.poll_interval = 1000ms;
    device.timeout = 500ms;
    device.points = std::move(points);
    return device;
}

config::GatewayConfig fins_only_config(config::FinsDeviceConfig device)
{
    config::GatewayConfig config;
    config.mqtt.host = "localhost";
    config.mqtt.port = 1883;
    config.mqtt.topic_prefix = "industrial";
    config.mqtt.client_id = "ieg-unit-test";
    config.fins.devices = {std::move(device)};
    return config;
}

// ---- Configuration -> FINS module ---------------------------------------------------------------

TEST(FinsSourceFactory, LocatorIsAssetSlashTag)
{
    EXPECT_EQ(detail::fins_point_locator(fins_point("pressure", 1)),
              "site01.line01.press03/pressure");
}

TEST(FinsSourceFactory, MapsEveryDeviceAndPointField)
{
    auto device = fins_device({});
    device.port = 9601;
    device.local_port = 9600;
    device.plc = {.network = 3, .node = 254, .unit = 16};
    device.gateway = {.network = 4, .node = 1, .unit = 251};
    device.poll_interval = 2000ms;
    device.timeout = 750ms;
    device.max_words_per_read = 100;
    device.dm_area_words = 30'000;
    auto flag = fins_point("running", 7, config::FinsDataType::Bool);
    flag.bit = 15;
    auto cycle = fins_point("cycle_time", 8, config::FinsDataType::Float32);
    cycle.word_order = config::FinsWordOrder::LowWordFirst;
    cycle.scale = 0.5;
    auto count = fins_point("count", 10, config::FinsDataType::Int32);
    count.word_order = config::FinsWordOrder::HighWordFirst;
    device.points = {fins_point("pressure", 29'001),
                     fins_point("signed", 2, config::FinsDataType::Int16),
                     flag,
                     cycle,
                     count,
                     fins_point("wide", 12, config::FinsDataType::UInt32)};
    device.points.back().word_order = config::FinsWordOrder::HighWordFirst;

    const auto source = detail::fins_source_config_from(device);
    EXPECT_EQ(source.source_id, "line1-cj2h");
    EXPECT_EQ(source.poll_interval, 2000ms);
    EXPECT_EQ(source.client.host, "127.0.0.1");
    EXPECT_EQ(source.client.port, 9601);
    EXPECT_EQ(source.client.local_port, 9600);
    EXPECT_EQ(source.client.route.plc, (fins::FinsAddress{.network = 3, .node = 254, .unit = 16}));
    EXPECT_EQ(source.client.route.gateway,
              (fins::FinsAddress{.network = 4, .node = 1, .unit = 251}));
    EXPECT_EQ(source.client.route.gateway_count, 0x02);
    EXPECT_EQ(source.client.timeout, 750ms);
    EXPECT_EQ(source.client.limits.max_words_per_read, 100);
    EXPECT_EQ(source.client.limits.dm_area_words, 30'000U);
    ASSERT_THAT(source.points, SizeIs(6));
    EXPECT_EQ(source.points[0],
              (fins::FinsPointConfig{.locator = "site01.line01.press03/pressure",
                                     .point = fins::DmPoint{.address = 29'001,
                                                            .type = fins::DmDataType::UInt16,
                                                            .word_order = std::nullopt,
                                                            .bit = std::nullopt,
                                                            .scale = std::nullopt}}));
    EXPECT_EQ(source.points[1].point.type, fins::DmDataType::Int16);
    EXPECT_EQ(source.points[2].point.type, fins::DmDataType::Bool);
    EXPECT_EQ(source.points[2].point.bit, std::optional<std::uint8_t>{15});
    EXPECT_EQ(source.points[3].point.type, fins::DmDataType::Float32);
    EXPECT_EQ(source.points[3].point.word_order, std::optional{fins::WordOrder::LowWordFirst});
    EXPECT_EQ(source.points[3].point.scale, std::optional{0.5});
    EXPECT_EQ(source.points[4].point.type, fins::DmDataType::Int32);
    EXPECT_EQ(source.points[4].point.word_order, std::optional{fins::WordOrder::HighWordFirst});
    EXPECT_EQ(source.points[5].point.type, fins::DmDataType::UInt32);
}

TEST(FinsSourceFactory, MapsRetrySettingsAndGapBridging)
{
    auto device = fins_device({fins_point("pressure", 1)});
    device.max_attempts = 4;
    device.retry_delay = 0ms;
    device.max_gap_words = 16;
    device.retryable_end_codes = {0x0201, 0x0A0B};
    const auto options = detail::fins_source_options_from(device);
    EXPECT_EQ(options.retry.max_attempts, 4);
    EXPECT_EQ(options.retry.retry_delay, 0ms);
    EXPECT_THAT(options.retry.retryable_end_codes,
                ElementsAre(fins::EndCodeRule{.mask = 0xFFFF, .value = 0x0201},
                            fins::EndCodeRule{.mask = 0xFFFF, .value = 0x0A0B}));
    EXPECT_EQ(options.max_gap_words, 16);
    // Not configurable in YAML: the module defaults.
    EXPECT_EQ(options.retry.failed_cycles_before_backoff,
              fins::RetryPolicy{}.failed_cycles_before_backoff);
    EXPECT_EQ(options.backoff_jitter, fins::FinsSourceOptions{}.backoff_jitter);
}

// Whether `device` builds an OmronFinsSource with its source ID.
::testing::AssertionResult builds_source(const config::FinsDeviceConfig& device)
{
    try {
        const auto source = detail::make_fins_source(device);
        if (source->id() != device.source_id) {
            return ::testing::AssertionFailure() << "unexpected source id " << source->id();
        }
        return ::testing::AssertionSuccess();
    } catch (const std::exception& error) {
        return ::testing::AssertionFailure() << device.source_id << ": " << error.what();
    }
}

TEST(FinsSourceFactory, EveryDeviceTheLoaderAcceptsBuildsASource)
{
    // The loader's rules and the module's validation agree: no accepted configuration is
    // rejected when the source is built (the example file covers every type and option).
    const auto config = config::load_config_file(IEG_FINS_EXAMPLE_CONFIG_PATH);
    ASSERT_FALSE(config.fins.devices.empty());
    for (const auto& device : config.fins.devices) {
        EXPECT_TRUE(builds_source(device));
    }
    auto edge = fins_device({fins_point("last", 32'767)});
    edge.max_words_per_read = 1;
    EXPECT_TRUE(builds_source(edge));
}

TEST(FinsSourceFactory, InvalidDeviceIsRejectedWhenTheSourceIsBuilt)
{
    // Defence in depth for configurations that bypass the loader.
    auto device = fins_device({fins_point("pressure", 1)});
    device.gateway.node = device.plc.node;
    EXPECT_THROW(static_cast<void>(detail::make_fins_source(device)), std::invalid_argument);
}

// ---- Item table and runtime factory
// ---------------------------------------------------------------

TEST(FinsItemTable, AddsOneSourcePerFinsDeviceAfterModbus)
{
    auto config =
        fins_only_config(fins_device({fins_point("pressure", 1), fins_point("state", 2)}));
    config::ModbusDeviceConfig modbus;
    modbus.source_id = "press-plc";
    modbus.host = "modbus-simulator";
    modbus.port = 502;
    modbus.unit_id = 1;
    modbus.points = {config::ModbusPointConfig{.asset = "site01.line01.press02",
                                               .tag = "pressure",
                                               .unit = "bar",
                                               .table = config::ModbusTable::HoldingRegisters,
                                               .offset = 0,
                                               .type = config::ModbusDataType::UInt16,
                                               .word_order = std::nullopt,
                                               .scale = std::nullopt}};
    config.modbus.devices = {modbus};

    const detail::ItemTable table{config};
    ASSERT_THAT(table.sources(), SizeIs(2));
    EXPECT_EQ(table.sources()[0].source_id, "press-plc");
    const auto& fins = table.sources()[1];
    EXPECT_EQ(fins.source_id, "line1-cj2h");
    EXPECT_EQ(fins.protocol, "fins_udp");
    EXPECT_EQ(fins.target, "127.0.0.1:9600");
    EXPECT_EQ(fins.items, (std::vector<acquisition::Item>{
                              {.id = 0, .locator = "site01.line01.press03/pressure"},
                              {.id = 1, .locator = "site01.line01.press03/state"}}));
    const auto* binding = table.find("line1-cj2h", 1);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->tag, "state");
    EXPECT_EQ(binding->protocol, "fins_udp");
    EXPECT_EQ(table.find("line1-cj2h", 2), nullptr);
}

TEST(FinsMakeGatewayRuntime, BuildsAFinsOnlyRuntimeWithoutNetworkActivity)
{
    const auto runtime =
        make_gateway_runtime(fins_only_config(fins_device({fins_point("pressure", 1)})));
    ASSERT_NE(runtime, nullptr);
    const auto items = runtime->item_diagnostics();
    ASSERT_THAT(items, SizeIs(1));
    EXPECT_EQ(items[0].source_id, "line1-cj2h");
    EXPECT_EQ(items[0].protocol, "fins_udp");
    EXPECT_EQ(items[0].locator, "site01.line01.press03/pressure");
}

TEST(FinsMakeGatewayRuntime, BuildsTheFinsExampleFile)
{
    const auto config = config::load_config_file(IEG_FINS_EXAMPLE_CONFIG_PATH);
    const auto runtime = make_gateway_runtime(config);
    ASSERT_NE(runtime, nullptr);
    EXPECT_THAT(runtime->item_diagnostics(), SizeIs(config.fins.devices.at(0).points.size()));
}

TEST(FinsMakeGatewayRuntime, InvalidFinsDeviceIsAStartupError)
{
    auto device = fins_device({fins_point("pressure", 1)});
    device.timeout = 2000ms; // longer than the poll interval; the loader would reject it
    EXPECT_THROW(static_cast<void>(make_gateway_runtime(fins_only_config(device))), StartupError);
}

// ---- End to end: GatewayRuntime + OmronFinsSource + fake PLC over UDP
// -------------------------------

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

// DM memory of the fake PLC: D29001 = 1234, D29002 = 0xFFFE (-2 as int16), everything else 0.
std::uint16_t word_at(std::uint16_t address)
{
    if (address == 29'001) {
        return 1234;
    }
    if (address == 29'002) {
        return 0xFFFE;
    }
    return 0;
}

// A fake PLC serving DM29001..DM29004; D29004 (second block) answers with end code 0x1103.
std::vector<fins::testing::PeerReply> answer(const fins::testing::Bytes& request)
{
    const auto start = static_cast<std::uint16_t>((request.at(13) << 8U) | request.at(14));
    const auto count = static_cast<std::uint16_t>((request.at(16) << 8U) | request.at(17));
    if (start == 29'004) {
        return {{.bytes = fins::testing::make_response(request, 0x1103, {})}};
    }
    std::vector<std::uint16_t> words;
    for (std::uint16_t i = 0; i < count; ++i) {
        words.push_back(word_at(static_cast<std::uint16_t>(start + i)));
    }
    return {
        {.bytes = fins::testing::make_response(request, 0x0000, fins::testing::word_bytes(words))}};
}

// What one run of GatewayRuntime + OmronFinsSource against the fake PLC produced.
struct EndToEndRun
{
    std::vector<domain::TelemetryPoint> points;
    std::vector<ItemDiagnostics> items;
    std::uint64_t no_value{};
};

// Runs the runtime with a real OmronFinsSource (FinsUdpClient) polling the fake PLC until four
// points (two cycles of the two readable points) were published, then stops it. Points:
// "pressure" D29001 uint16 * 0.1, "signed" D29002 int16, "refused" D29004 (end code 0x1103).
EndToEndRun run_against_fake_plc()
{
    const fins::testing::FakeFinsPeer plc(answer);
    auto scaled = fins_point("pressure", 29'001);
    scaled.scale = 0.1;
    auto device = fins_device({scaled, fins_point("signed", 29'002, config::FinsDataType::Int16),
                               fins_point("refused", 29'004)});
    device.port = plc.port();
    device.poll_interval = 200ms;
    device.timeout = 200ms;
    const auto config = fins_only_config(device);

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
    sources.push_back(detail::make_fins_source(config.fins.devices[0]));
    GatewayRuntime runtime{
        config, std::move(sources), std::move(publisher),
        RuntimeOptions{.queue_capacity = 1000, .drain_timeout = 1000ms, .report_interval = 60s}};
    runtime.start();
    std::thread([&] { publisher_status({output::PublisherState::Connected, ""}); }).join();
    EXPECT_TRUE(published.wait_for(4));
    runtime.stop();
    return EndToEndRun{.points = published.points(),
                       .items = runtime.item_diagnostics(),
                       .no_value = runtime.stats().no_value};
}

TEST(FinsEndToEnd, PublishesPolledDmValuesWithFinsMetadata)
{
    const auto run = run_against_fake_plc();
    const auto pressure = std::ranges::find(run.points, "pressure", &domain::TelemetryPoint::tag);
    ASSERT_NE(pressure, run.points.end());
    EXPECT_EQ(pressure->asset, "site01.line01.press03");
    EXPECT_EQ(pressure->unit, "bar");
    EXPECT_EQ(pressure->value, domain::TelemetryValue{1234 * 0.1});
    EXPECT_EQ(pressure->quality, domain::DataQuality::Good);
    EXPECT_EQ(pressure->protocol, "fins_udp");
    EXPECT_FALSE(pressure->source_timestamp.has_value()); // FINS DM reads carry none
    const auto signed_value = std::ranges::find(run.points, "signed", &domain::TelemetryPoint::tag);
    ASSERT_NE(signed_value, run.points.end());
    EXPECT_EQ(signed_value->value, domain::TelemetryValue{std::int64_t{-2}});
}

TEST(FinsEndToEnd, FailedReadsAreCountedWithTheRawEndCodeAndNeverPublished)
{
    const auto run = run_against_fake_plc();
    EXPECT_EQ(std::ranges::count(run.points, "refused", &domain::TelemetryPoint::tag), 0);
    const auto refused = std::ranges::find(run.items, "refused", &ItemDiagnostics::tag);
    ASSERT_NE(refused, run.items.end());
    EXPECT_GE(refused->no_value, 1U);
    EXPECT_EQ(refused->last_no_value_status, std::optional<acquisition::NativeStatusCode>{0x1103});
    EXPECT_EQ(refused->last_no_value_diagnostic, "fins_end_code_0x1103");
    EXPECT_EQ(run.no_value, refused->no_value);
}

} // namespace
} // namespace ieg::runtime
