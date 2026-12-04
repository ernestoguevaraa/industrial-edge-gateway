// "slmp" configuration section (Mitsubishi SLMP 3E binary over TCP, MVP 5): defaults, every
// option, the example file, mixed deployments and every validation rule.

#include "config/config_test_support.hpp"
#include "ieg/config/config_loader.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ieg::config {
namespace {

using namespace std::chrono_literals;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::SizeIs;

constexpr std::string_view kMqtt = "mqtt:\n"
                                   "  host: localhost\n"
                                   "  port: 1883\n"
                                   "  qos: 1\n"
                                   "  topic_prefix: industrial\n";

// Prefixes every '\n'-separated line of `lines` with `indent`.
std::string indented(std::string_view lines, std::string_view indent)
{
    std::string text;
    std::size_t start = 0;
    while (start <= lines.size()) {
        const auto end = std::min(lines.find('\n', start), lines.size());
        text += std::format("{}{}\n", indent, lines.substr(start, end - start));
        start = end + 1;
    }
    return text;
}

struct Point
{
    std::string asset = "site01.line02.filler01";
    std::string tag = "state";
    std::string d_address = "100";
    std::string type = "uint16";
    std::string extra = "# no extra keys";

    [[nodiscard]] std::string str() const
    {
        std::string text = std::format("        - asset: {}\n"
                                       "          tag: {}\n"
                                       "          d_address: {}\n"
                                       "          type: {}\n",
                                       asset, tag, d_address, type);
        text += indented(extra, "          ");
        return text;
    }
};

struct Device
{
    std::string source_id = "line2-fx5u";
    std::string host = "plc";
    std::string port = "5000";
    std::string extra = "# no extra keys";
    std::vector<Point> points{Point{}};

    [[nodiscard]] std::string str() const
    {
        std::string text = std::format("    - source_id: {}\n"
                                       "      host: {}\n"
                                       "      port: {}\n",
                                       source_id, host, port);
        text += indented(extra, "      ");
        text += "      points:\n";
        for (const auto& point : points) {
            text += point.str();
        }
        return text;
    }
};

std::string slmp_section(const std::vector<Device>& devices)
{
    std::string text = "slmp:\n  devices:\n";
    for (const auto& device : devices) {
        text += device.str();
    }
    return text;
}

std::string slmp_only(const std::vector<Device>& devices)
{
    return std::string{kMqtt} + slmp_section(devices);
}

std::string with_device(Device device)
{
    return slmp_only({std::move(device)});
}

std::string with_point(Point point)
{
    Device device;
    device.points = {std::move(point)};
    return with_device(std::move(device));
}

std::string with_device_extra(std::string extra)
{
    Device device;
    device.extra = std::move(extra);
    return with_device(std::move(device));
}

std::string with_point_extra(std::string type, std::string extra)
{
    Point point;
    point.type = std::move(type);
    point.extra = std::move(extra);
    return with_point(std::move(point));
}

// Exactly one error, mentioning both the path and the problem.
::testing::Matcher<std::vector<std::string>> single_error(std::string_view path,
                                                          std::string_view problem)
{
    return ElementsAre(AllOf(HasSubstr(std::string{path}), HasSubstr(std::string{problem})));
}

// `yaml` without its (exactly one) line `line` (given without the trailing newline).
std::string without_line(std::string yaml, std::string_view line)
{
    const std::string full = std::string{line} + "\n";
    const auto at = yaml.find(full);
    EXPECT_NE(at, std::string::npos) << "line not found: " << line;
    if (at != std::string::npos) {
        yaml.erase(at, full.size());
    }
    return yaml;
}

SlmpDeviceConfig only_device(const std::string& yaml)
{
    return parse_config(yaml).slmp.devices.at(0);
}

// ---- Valid configurations ----------------------------------------------------------------------

TEST(SlmpConfig, MinimalDeviceGetsTheDocumentedDefaults)
{
    const auto config = parse_config(slmp_only({Device{}}));
    EXPECT_FALSE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, IsEmpty());
    EXPECT_THAT(config.fins.devices, IsEmpty());
    ASSERT_THAT(config.slmp.devices, SizeIs(1));
    const auto& device = config.slmp.devices[0];
    EXPECT_EQ(device.source_id, "line2-fx5u");
    EXPECT_EQ(device.host, "plc");
    EXPECT_EQ(device.port, 5000);
    EXPECT_EQ(device.route,
              (SlmpRouteConfig{
                  .network = 0x00, .station = 0xFF, .module_io = 0x03FF, .multidrop = 0x00}));
    EXPECT_EQ(device.monitoring_timer, 1000ms);
    EXPECT_EQ(device.poll_interval, 1000ms);
    EXPECT_EQ(device.timeout, 1000ms);
    EXPECT_EQ(device.connect_timeout, 1000ms);
    EXPECT_EQ(device.max_words_per_read, 960);
    EXPECT_EQ(device.d_area_words, 8000U);
    EXPECT_EQ(device.max_gap_words, 0);
    EXPECT_EQ(device.max_attempts, 2);
    EXPECT_EQ(device.retry_delay, 100ms);
    EXPECT_THAT(device.retryable_end_codes, IsEmpty());
    ASSERT_THAT(device.points, SizeIs(1));
    EXPECT_EQ(device.points[0], (SlmpPointConfig{.asset = "site01.line02.filler01",
                                                 .tag = "state",
                                                 .unit = "",
                                                 .d_address = 100,
                                                 .type = SlmpDataType::UInt16,
                                                 .word_order = std::nullopt,
                                                 .bit = std::nullopt,
                                                 .scale = std::nullopt}));
}

TEST(SlmpConfig, DefaultTimeoutNeverExceedsAShortPollInterval)
{
    const auto device = only_device(with_device_extra("poll_interval_ms: 200"));
    EXPECT_EQ(device.timeout, 200ms);
    EXPECT_EQ(device.connect_timeout, 1000ms); // the connect timeout is independent
}

TEST(SlmpConfig, ReadsEveryDeviceOption)
{
    const auto device =
        only_device(with_device_extra("route:\n"
                                      "  network: 1\n"
                                      "  station: 0x02\n"
                                      "  module_io: 0x03E0\n"
                                      "  multidrop: 5\n"
                                      "monitoring_timer_ms: 2500\n"
                                      "poll_interval_ms: 2000\n"
                                      "timeout_ms: 750\n"
                                      "connect_timeout_ms: 3000\n"
                                      "max_words_per_read: 100\n"
                                      "d_area_words: 12288\n"
                                      "max_gap_words: 8\n"
                                      "retry:\n"
                                      "  max_attempts: 3\n"
                                      "  retry_delay_ms: 0\n"
                                      "  retryable_end_codes: [\"0xC059\", 0xc05B]"));
    EXPECT_EQ(device.route,
              (SlmpRouteConfig{.network = 1, .station = 2, .module_io = 0x03E0, .multidrop = 5}));
    EXPECT_EQ(device.monitoring_timer, 2500ms);
    EXPECT_EQ(device.poll_interval, 2000ms);
    EXPECT_EQ(device.timeout, 750ms);
    EXPECT_EQ(device.connect_timeout, 3000ms);
    EXPECT_EQ(device.max_words_per_read, 100);
    EXPECT_EQ(device.d_area_words, 12'288U);
    EXPECT_EQ(device.max_gap_words, 8);
    EXPECT_EQ(device.max_attempts, 3);
    EXPECT_EQ(device.retry_delay, 0ms);
    EXPECT_THAT(device.retryable_end_codes, ElementsAre(0xC059, 0xC05B));
}

TEST(SlmpConfig, RouteFieldsAcceptDecimalAndHexAndKeepTheOtherDefaults)
{
    const auto route = only_device(with_device_extra("route:\n"
                                                     "  station: 255\n"
                                                     "  module_io: 1023\n"))
                           .route;
    EXPECT_EQ(route,
              (SlmpRouteConfig{
                  .network = 0x00, .station = 0xFF, .module_io = 0x03FF, .multidrop = 0x00}));
    const auto top = only_device(with_device_extra("route:\n"
                                                   "  network: 0xff\n"
                                                   "  module_io: 0XFFFF\n"))
                         .route;
    EXPECT_EQ(top.network, 0xFF);
    EXPECT_EQ(top.module_io, 0xFFFF);
    EXPECT_EQ(only_device(with_device_extra("route: {}")).route, SlmpRouteConfig{});
}

TEST(SlmpConfig, MonitoringTimerBoundsAreMultiplesOf250)
{
    EXPECT_EQ(only_device(with_device_extra("monitoring_timer_ms: 250")).monitoring_timer, 250ms);
    EXPECT_EQ(only_device(with_device_extra("monitoring_timer_ms: 16383750")).monitoring_timer,
              16'383'750ms);
}

TEST(SlmpConfig, ReadsEveryPointTypeAndOption)
{
    Device device;
    device.extra = "d_area_words: 16777216";
    device.points = {
        Point{.tag = "a", .d_address = "0", .type = "int16", .extra = "scale: 0.1\nunit: degC"},
        Point{.tag = "b",
              .d_address = "16777214",
              .type = "float32",
              .extra = "word_order: low_word_first\nscale: -2.5"},
        Point{.tag = "c",
              .d_address = "100000",
              .type = "uint32",
              .extra = "word_order: high_word_first"},
        Point{.tag = "d",
              .d_address = "100000",
              .type = "int32",
              .extra = "word_order: low_word_first"},
        Point{.tag = "e", .d_address = "16777215", .type = "bool", .extra = "bit: 15"},
        Point{.tag = "f", .d_address = "5", .type = "bool", .extra = "bit: 0"},
    };
    const auto points = only_device(with_device(device)).points;
    ASSERT_THAT(points, SizeIs(6));
    EXPECT_EQ(points[0].type, SlmpDataType::Int16);
    EXPECT_EQ(points[0].scale, std::optional{0.1});
    EXPECT_EQ(points[0].unit, "degC");
    EXPECT_EQ(points[1], (SlmpPointConfig{.asset = "site01.line02.filler01",
                                          .tag = "b",
                                          .unit = "",
                                          .d_address = 16'777'214,
                                          .type = SlmpDataType::Float32,
                                          .word_order = SlmpWordOrder::LowWordFirst,
                                          .bit = std::nullopt,
                                          .scale = -2.5}));
    EXPECT_EQ(points[2].word_order, std::optional{SlmpWordOrder::HighWordFirst});
    EXPECT_EQ(points[2].d_address, 100'000U);
    EXPECT_EQ(points[3].type, SlmpDataType::Int32);
    EXPECT_EQ(points[4].bit, std::optional<std::uint8_t>{15});
    EXPECT_EQ(points[5].bit, std::optional<std::uint8_t>{0});
}

TEST(SlmpConfig, LoadsTheSlmpExampleFile)
{
    const auto config = load_config_file(IEG_SLMP_EXAMPLE_CONFIG_PATH);
    EXPECT_FALSE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, IsEmpty());
    EXPECT_THAT(config.fins.devices, IsEmpty());
    ASSERT_THAT(config.slmp.devices, SizeIs(1));
    const auto& device = config.slmp.devices[0];
    EXPECT_EQ(device.source_id, "line2-fx5u");
    EXPECT_EQ(device.host, "slmp-simulator");
    EXPECT_EQ(device.port, 5000);
    EXPECT_EQ(device.route, SlmpRouteConfig{});
    EXPECT_EQ(device.monitoring_timer, 1000ms);
    EXPECT_EQ(device.timeout, 500ms);
    EXPECT_EQ(device.max_words_per_read, 960);
    EXPECT_EQ(device.d_area_words, 8000U);
    ASSERT_THAT(device.points, SizeIs(9));
    EXPECT_EQ(device.points[3].type, SlmpDataType::Float32);
    EXPECT_EQ(device.points[3].word_order, std::optional{SlmpWordOrder::LowWordFirst});
    EXPECT_EQ(device.points[5].bit, std::optional<std::uint8_t>{15});
    EXPECT_EQ(device.points[6].type, SlmpDataType::Int32);
    EXPECT_EQ(device.points[6].word_order, std::optional{SlmpWordOrder::HighWordFirst});
    EXPECT_EQ(device.points[7].type, SlmpDataType::Float32);
    EXPECT_EQ(device.points[7].word_order, std::optional{SlmpWordOrder::HighWordFirst});
    EXPECT_EQ(device.points[8].d_address, 400U);
}

TEST(SlmpConfig, ExistingExamplesHaveNoSlmpDevices)
{
    EXPECT_THAT(load_config_file(IEG_EXAMPLE_CONFIG_PATH).slmp.devices, IsEmpty());
    EXPECT_THAT(load_config_file(IEG_MIXED_EXAMPLE_CONFIG_PATH).slmp.devices, IsEmpty());
    EXPECT_THAT(load_config_file(IEG_FINS_EXAMPLE_CONFIG_PATH).slmp.devices, IsEmpty());
    EXPECT_THAT(load_config_file(IEG_PERSISTENCE_EXAMPLE_CONFIG_PATH).slmp.devices, IsEmpty());
}

TEST(SlmpConfig, CombinesWithOpcUaModbusAndFins)
{
    const std::string yaml = std::string{kMqtt} +
                             "opcua:\n"
                             "  endpoint: \"opc.tcp://localhost:4840\"\n"
                             "  subscription_interval_ms: 1000\n"
                             "assets:\n"
                             "  - asset: site01.line01.press01\n"
                             "    nodes:\n"
                             "      - node_id: \"ns=2;s=Pressure\"\n"
                             "        tag: pressure\n"
                             "modbus:\n"
                             "  devices:\n"
                             "    - source_id: press-plc\n"
                             "      host: modbus\n"
                             "      unit_id: 1\n"
                             "      points:\n"
                             "        - asset: site01.line01.press02\n"
                             "          tag: pressure\n"
                             "          table: holding_registers\n"
                             "          offset: 0\n"
                             "          type: uint16\n"
                             "fins:\n"
                             "  devices:\n"
                             "    - source_id: line1-cj2h\n"
                             "      host: cj2h\n"
                             "      plc: { node: 10 }\n"
                             "      gateway: { node: 20 }\n"
                             "      points:\n"
                             "        - asset: site01.line01.press03\n"
                             "          tag: pressure\n"
                             "          dm_address: 1\n"
                             "          type: uint16\n" +
                             slmp_section({Device{}});
    const auto config = parse_config(yaml);
    EXPECT_TRUE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, SizeIs(1));
    EXPECT_THAT(config.fins.devices, SizeIs(1));
    EXPECT_THAT(config.slmp.devices, SizeIs(1));
}

TEST(SlmpConfig, SeveralDevicesMayShareAnEndpoint)
{
    // Two connections to one PLC (e.g. different routes) are allowed; the PLC limits them.
    const Device first;
    Device second;
    second.source_id = "line2-fx5u-b";
    second.extra = "route:\n  station: 1";
    second.points[0].tag = "other";
    EXPECT_THAT(parse_config(slmp_only({first, second})).slmp.devices, SizeIs(2));
}

// ---- Device validation -------------------------------------------------------------------------

TEST(SlmpConfig, PortIsRequired)
{
    const auto yaml = without_line(with_device(Device{}), "      port: 5000");
    EXPECT_THAT(errors_for(yaml), single_error("slmp.devices[0]", "missing required key 'port'"));
    for (const std::string port : {"0", "65536", "\"5000\"", "-1"}) {
        Device device;
        device.port = port;
        EXPECT_THAT(errors_for(with_device(device)),
                    single_error("slmp.devices[0].port", "between 1 and 65535"))
            << port;
    }
}

TEST(SlmpConfig, RequiresAValidHost)
{
    const auto yaml = without_line(with_device(Device{}), "      host: plc");
    EXPECT_THAT(errors_for(yaml), single_error("slmp.devices[0]", "missing required key 'host'"));
    Device spaced;
    spaced.host = "\"plc 1\"";
    EXPECT_THAT(errors_for(with_device(spaced)),
                single_error("slmp.devices[0].host", "must not contain whitespace"));
}

std::vector<std::string> route_errors(const std::string& route)
{
    return errors_for(with_device_extra("route:\n" + route));
}

TEST(SlmpConfig, RejectsRouteValuesOutOfRange)
{
    EXPECT_THAT(route_errors("  network: 256"),
                single_error("slmp.devices[0].route.network", "between 0 and 255"));
    EXPECT_THAT(route_errors("  station: 0x100"),
                single_error("slmp.devices[0].route.station", "between 0 and 255"));
    EXPECT_THAT(route_errors("  module_io: 0x10000"),
                single_error("slmp.devices[0].route.module_io", "between 0 and 65535"));
    EXPECT_THAT(route_errors("  multidrop: -1"),
                single_error("slmp.devices[0].route.multidrop", "between 0 and 255"));
}

TEST(SlmpConfig, RejectsMalformedRoutes)
{
    EXPECT_THAT(route_errors("  station: \"0xFF\""),
                single_error("slmp.devices[0].route.station", "got a quoted string"));
    EXPECT_THAT(route_errors("  station: 0x"),
                single_error("slmp.devices[0].route.station", "hex such as 0xFF"));
    EXPECT_THAT(route_errors("  station: FF"),
                single_error("slmp.devices[0].route.station", "got 'FF'"));
    EXPECT_THAT(route_errors("  node: 1"),
                single_error("slmp.devices[0].route", "unknown key 'node'"));
    EXPECT_THAT(errors_for(with_device_extra("route: 0x03FF")),
                single_error("slmp.devices[0].route", "expected a mapping"));
}

TEST(SlmpConfig, MonitoringTimerMustBeAPositiveMultipleOf250)
{
    EXPECT_THAT(errors_for(with_device_extra("monitoring_timer_ms: 0")),
                single_error("slmp.devices[0].monitoring_timer_ms", "between 250 and 16383750"));
    EXPECT_THAT(errors_for(with_device_extra("monitoring_timer_ms: 16384000")),
                single_error("slmp.devices[0].monitoring_timer_ms", "between 250 and 16383750"));
    EXPECT_THAT(
        errors_for(with_device_extra("monitoring_timer_ms: 1100")),
        single_error("slmp.devices[0].monitoring_timer_ms", "1100 is not a multiple of 250 ms"));
}

TEST(SlmpConfig, TimeoutsAreValidated)
{
    EXPECT_THAT(errors_for(with_device_extra("poll_interval_ms: 500\ntimeout_ms: 501")),
                single_error("slmp.devices[0].timeout_ms", "must not exceed poll_interval_ms"));
    EXPECT_THAT(errors_for(with_device_extra("connect_timeout_ms: 9")),
                single_error("slmp.devices[0].connect_timeout_ms", "between 10 and 60000"));
    EXPECT_THAT(errors_for(with_device_extra("connect_timeout_ms: 60001")),
                single_error("slmp.devices[0].connect_timeout_ms", "between 10 and 60000"));
    // A connect timeout longer than the poll interval is allowed.
    EXPECT_NO_THROW(static_cast<void>(
        parse_config(with_device_extra("poll_interval_ms: 500\nconnect_timeout_ms: 5000"))));
}

TEST(SlmpConfig, RejectsLimitsOutsideTheSlmpBounds)
{
    EXPECT_THAT(errors_for(with_device_extra("max_words_per_read: 0")),
                single_error("slmp.devices[0].max_words_per_read", "between 1 and 960"));
    EXPECT_THAT(errors_for(with_device_extra("max_words_per_read: 961")),
                single_error("slmp.devices[0].max_words_per_read", "between 1 and 960"));
    EXPECT_THAT(errors_for(with_device_extra("d_area_words: 0")),
                single_error("slmp.devices[0].d_area_words", "between 1 and 16777216"));
    EXPECT_THAT(errors_for(with_device_extra("d_area_words: 16777217")),
                single_error("slmp.devices[0].d_area_words", "between 1 and 16777216"));
    EXPECT_THAT(errors_for(with_device_extra("max_gap_words: 960")),
                single_error("slmp.devices[0].max_gap_words", "between 0 and 959"));
}

TEST(SlmpConfig, RejectsInvalidRetrySettings)
{
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  max_attempts: 0")),
                single_error("slmp.devices[0].retry.max_attempts", "between 1 and 5"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  max_attempts: 6")),
                single_error("slmp.devices[0].retry.max_attempts", "between 1 and 5"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  retry_delay_ms: 5001")),
                single_error("slmp.devices[0].retry.retry_delay_ms", "between 0 and 5000"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  reconnect: true")),
                single_error("slmp.devices[0].retry", "unknown key 'reconnect'"));
    EXPECT_THAT(errors_for(with_device_extra("retry: 2")),
                single_error("slmp.devices[0].retry", "expected a mapping"));
}

TEST(SlmpConfig, RetryableEndCodesMustBeNonzeroFourDigitHex)
{
    for (const std::string code : {"\"C059\"", "\"0xC05\"", "\"0x00000\"", "\"0x0000\"",
                                   "\"0xZZZZ\"", "49241", "{ code: 1 }"}) {
        EXPECT_THAT(errors_for(with_device_extra("retry:\n  retryable_end_codes: [" + code + "]")),
                    single_error("slmp.devices[0].retry.retryable_end_codes[0]",
                                 "nonzero SLMP end code written as 0x and four hex digits"))
            << code;
    }
    EXPECT_THAT(
        errors_for(with_device_extra("retry:\n  retryable_end_codes: [\"0xC059\", \"0xc059\"]")),
        single_error("slmp.devices[0].retry.retryable_end_codes[1]", "duplicate end code 0xC059"));
}

TEST(SlmpConfig, RejectsUnknownKeysAndMissingDevices)
{
    EXPECT_THAT(errors_for(with_device_extra("plc: { node: 1 }")),
                single_error("slmp.devices[0]", "unknown key 'plc'"));
    EXPECT_THAT(errors_for(with_device_extra("monitoring_timer: 4")),
                single_error("slmp.devices[0]", "unknown key 'monitoring_timer'"));
    EXPECT_THAT(errors_for(std::string{kMqtt} + "slmp:\n  devices: []\n"),
                single_error("slmp.devices", "must contain at least one device"));
    EXPECT_THAT(errors_for(std::string{kMqtt} + "slmp: {}\n"),
                single_error("slmp", "missing required key 'devices'"));
    EXPECT_THAT(errors_for(std::string{kMqtt} + "slmp: []\n"),
                single_error("slmp", "expected a mapping"));
}

// ---- Source IDs and tags across sources ----------------------------------------------------

TEST(SlmpConfig, SourceIdsAreValidatedAndUniqueAcrossEveryPolledProtocol)
{
    Device reserved;
    reserved.source_id = "opcua-main";
    EXPECT_THAT(errors_for(with_device(reserved)),
                single_error("slmp.devices[0].source_id", "reserved for the OPC UA source"));
    Device invalid;
    invalid.source_id = "Line2";
    EXPECT_THAT(errors_for(with_device(invalid)),
                single_error("slmp.devices[0].source_id", "is invalid"));

    const std::string yaml = std::string{kMqtt} +
                             "fins:\n"
                             "  devices:\n"
                             "    - source_id: line2-fx5u\n"
                             "      host: cj2h\n"
                             "      plc: { node: 10 }\n"
                             "      gateway: { node: 20 }\n"
                             "      points:\n"
                             "        - asset: site01.line01.press03\n"
                             "          tag: pressure\n"
                             "          dm_address: 1\n"
                             "          type: uint16\n" +
                             slmp_section({Device{}});
    EXPECT_THAT(errors_for(yaml),
                single_error("slmp.devices[0].source_id", "duplicate source_id 'line2-fx5u'"));

    const Device first;
    Device second;
    second.points[0].tag = "other";
    EXPECT_THAT(errors_for(slmp_only({first, second})),
                single_error("slmp.devices[1].source_id", "duplicate source_id 'line2-fx5u'"));
}

TEST(SlmpConfig, AssetTagPairsAreUniqueAcrossEverySource)
{
    const Device first;
    Device second;
    second.source_id = "line2-fx5u-b";
    EXPECT_THAT(errors_for(slmp_only({first, second})),
                single_error("slmp.devices[1].points[0].tag",
                             "duplicate tag 'state' for asset 'site01.line02.filler01'"));
}

TEST(SlmpConfig, MessagesForMissingSourcesMentionSlmp)
{
    EXPECT_THAT(errors_for(""), ElementsAre(HasSubstr("slmp")));
    EXPECT_THAT(errors_for(std::string{kMqtt}),
                ElementsAre(AllOf(HasSubstr("no acquisition source configured"),
                                  HasSubstr("'slmp' (Mitsubishi SLMP)"))));
}

// ---- Point validation ------------------------------------------------------------------------

TEST(SlmpConfig, RequiresAValidDecimalDAddress)
{
    const auto yaml = without_line(with_point(Point{}), "          d_address: 100");
    EXPECT_THAT(errors_for(yaml),
                single_error("slmp.devices[0].points[0]", "missing required key 'd_address'"));

    for (const std::string address : {"16777216", "-1", "D100", "\"100\"", "0x64"}) {
        Point point;
        point.d_address = address;
        EXPECT_THAT(errors_for(with_point(point)),
                    single_error("slmp.devices[0].points[0].d_address",
                                 "decimal D register number between 0 and 16777215"))
            << address;
    }
}

TEST(SlmpConfig, RejectsUnknownTypesAndKeys)
{
    Point bcd;
    bcd.type = "bcd16";
    EXPECT_THAT(errors_for(with_point(bcd)),
                single_error("slmp.devices[0].points[0].type",
                             "expected one of: bool, uint16, int16, uint32, int32, float32"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "dm_address: 3")),
                single_error("slmp.devices[0].points[0]", "unknown key 'dm_address'"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "device: W")),
                single_error("slmp.devices[0].points[0]", "unknown key 'device'"));
}

TEST(SlmpConfig, WordOrderIsRequiredExactlyForThirtyTwoBitTypes)
{
    for (const std::string type : {"uint32", "int32", "float32"}) {
        EXPECT_THAT(errors_for(with_point_extra(type, "# none")),
                    single_error("slmp.devices[0].points[0]",
                                 "missing required key 'word_order' for 32-bit type"))
            << type;
    }
    EXPECT_THAT(
        errors_for(with_point_extra("uint16", "word_order: high_word_first")),
        single_error("slmp.devices[0].points[0].word_order", "only valid for 32-bit types"));
    EXPECT_THAT(errors_for(with_point_extra("float32", "word_order: cdab")),
                single_error("slmp.devices[0].points[0].word_order",
                             "expected one of: high_word_first, low_word_first"));
}

TEST(SlmpConfig, BitIsRequiredExactlyForBool)
{
    EXPECT_THAT(errors_for(with_point_extra("bool", "# none")),
                single_error("slmp.devices[0].points[0]", "missing required key 'bit'"));
    EXPECT_THAT(errors_for(with_point_extra("bool", "bit: 16")),
                single_error("slmp.devices[0].points[0].bit", "between 0 and 15"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "bit: 3")),
                single_error("slmp.devices[0].points[0].bit", "only valid for type 'bool'"));
}

TEST(SlmpConfig, ScaleMustBeFiniteNonZeroAndNotForBool)
{
    EXPECT_THAT(errors_for(with_point_extra("bool", "bit: 0\nscale: 2")),
                single_error("slmp.devices[0].points[0].scale", "not valid for type 'bool'"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "scale: 0")),
                single_error("slmp.devices[0].points[0].scale", "finite, non-zero number"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "scale: .nan")),
                single_error("slmp.devices[0].points[0].scale", "finite, non-zero number"));
}

TEST(SlmpConfig, PointsMustLieInsideTheConfiguredDRange)
{
    // The conservative default range D0..D7999.
    Point last_word;
    last_word.d_address = "7999";
    last_word.type = "uint32";
    last_word.extra = "word_order: low_word_first";
    EXPECT_THAT(
        errors_for(with_point(last_word)),
        single_error("slmp.devices[0].points[0].d_address",
                     "needs D7999..D8000, beyond the D range D0..D7999 (d_area_words 8000)"));
    Point beyond;
    beyond.d_address = "8000";
    EXPECT_THAT(errors_for(with_point(beyond)), single_error("slmp.devices[0].points[0].d_address",
                                                             "beyond the D range D0..D7999"));

    // A configured larger range admits it.
    Device larger;
    larger.extra = "d_area_words: 12288";
    larger.points = {last_word};
    EXPECT_NO_THROW(static_cast<void>(parse_config(with_device(larger))));

    Device small;
    small.extra = "d_area_words: 100";
    small.points[0].d_address = "100";
    EXPECT_THAT(errors_for(with_device(small)),
                single_error("slmp.devices[0].points[0].d_address",
                             "beyond the D range D0..D99 (d_area_words 100)"));

    Device one_word_reads;
    one_word_reads.extra = "max_words_per_read: 1";
    one_word_reads.points[0].type = "int32";
    one_word_reads.points[0].extra = "word_order: low_word_first";
    EXPECT_THAT(errors_for(with_device(one_word_reads)),
                single_error("slmp.devices[0].points[0].d_address",
                             "needs 2 words in one read, but max_words_per_read is 1"));
}

TEST(SlmpConfig, ReportsEveryProblemAtOnce)
{
    Device device;
    device.port = "0";
    device.extra = "monitoring_timer_ms: 300";
    device.points = {Point{.tag = "a", .d_address = "9000"}, Point{.tag = "b", .type = "float32"}};
    EXPECT_THAT(errors_for(with_device(device)), SizeIs(4));
}

} // namespace
} // namespace ieg::config
