// "fins" configuration section (Omron FINS/UDP, MVP 4): defaults, every option, the example file,
// mixed deployments and every validation rule.

#include "config/config_test_support.hpp"
#include "ieg/config/config_loader.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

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
    std::string asset = "site01.line01.press03";
    std::string tag = "pressure";
    std::string dm_address = "29001";
    std::string type = "uint16";
    std::string extra = "# no extra keys";

    [[nodiscard]] std::string str() const
    {
        std::string text = std::format("        - asset: {}\n"
                                       "          tag: {}\n"
                                       "          dm_address: {}\n"
                                       "          type: {}\n",
                                       asset, tag, dm_address, type);
        text += indented(extra, "          ");
        return text;
    }
};

struct Device
{
    std::string source_id = "line1-cj2h";
    std::string host = "plc";
    std::string plc = "{ node: 10 }";
    std::string gateway = "{ node: 20 }";
    std::string extra = "# no extra keys";
    std::vector<Point> points{Point{}};

    [[nodiscard]] std::string str() const
    {
        std::string text = std::format("    - source_id: {}\n"
                                       "      host: {}\n"
                                       "      plc: {}\n"
                                       "      gateway: {}\n",
                                       source_id, host, plc, gateway);
        text += indented(extra, "      ");
        text += "      points:\n";
        for (const auto& point : points) {
            text += point.str();
        }
        return text;
    }
};

std::string fins_section(const std::vector<Device>& devices)
{
    std::string text = "fins:\n  devices:\n";
    for (const auto& device : devices) {
        text += device.str();
    }
    return text;
}

std::string fins_only(const std::vector<Device>& devices)
{
    return std::string{kMqtt} + fins_section(devices);
}

std::string with_device(Device device)
{
    return fins_only({std::move(device)});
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

FinsDeviceConfig only_device(const std::string& yaml)
{
    return parse_config(yaml).fins.devices.at(0);
}

// ---- Valid configurations ----------------------------------------------------------------------

TEST(FinsConfig, MinimalDeviceGetsTheDocumentedDefaults)
{
    const auto config = parse_config(fins_only({Device{}}));
    EXPECT_FALSE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, IsEmpty());
    ASSERT_THAT(config.fins.devices, SizeIs(1));
    const auto& device = config.fins.devices[0];
    EXPECT_EQ(device.source_id, "line1-cj2h");
    EXPECT_EQ(device.host, "plc");
    EXPECT_EQ(device.port, 9600);
    EXPECT_EQ(device.local_port, 0);
    EXPECT_EQ(device.plc, (FinsNodeAddress{.network = 0, .node = 10, .unit = 0}));
    EXPECT_EQ(device.gateway, (FinsNodeAddress{.network = 0, .node = 20, .unit = 0}));
    EXPECT_EQ(device.poll_interval, 1000ms);
    EXPECT_EQ(device.timeout, 1000ms);
    EXPECT_EQ(device.max_words_per_read, 999);
    EXPECT_EQ(device.dm_area_words, 32'768U);
    EXPECT_EQ(device.max_gap_words, 0);
    EXPECT_EQ(device.max_attempts, 2);
    EXPECT_EQ(device.retry_delay, 100ms);
    EXPECT_THAT(device.retryable_end_codes, IsEmpty());
    ASSERT_THAT(device.points, SizeIs(1));
    EXPECT_EQ(device.points[0], (FinsPointConfig{.asset = "site01.line01.press03",
                                                 .tag = "pressure",
                                                 .unit = "",
                                                 .dm_address = 29001,
                                                 .type = FinsDataType::UInt16,
                                                 .word_order = std::nullopt,
                                                 .bit = std::nullopt,
                                                 .scale = std::nullopt}));
}

TEST(FinsConfig, DefaultTimeoutNeverExceedsAShortPollInterval)
{
    EXPECT_EQ(only_device(with_device_extra("poll_interval_ms: 200")).timeout, 200ms);
}

TEST(FinsConfig, ReadsEveryDeviceOption)
{
    const auto device =
        only_device(with_device_extra("port: 9601\n"
                                      "local_port: 9600\n"
                                      "poll_interval_ms: 2000\n"
                                      "timeout_ms: 750\n"
                                      "max_words_per_read: 100\n"
                                      "dm_area_words: 30000\n"
                                      "max_gap_words: 8\n"
                                      "retry:\n"
                                      "  max_attempts: 3\n"
                                      "  retry_delay_ms: 0\n"
                                      "  retryable_end_codes: [\"0x0201\", 0x0a0B]"));
    EXPECT_EQ(device.port, 9601);
    EXPECT_EQ(device.local_port, 9600);
    EXPECT_EQ(device.poll_interval, 2000ms);
    EXPECT_EQ(device.timeout, 750ms);
    EXPECT_EQ(device.max_words_per_read, 100);
    EXPECT_EQ(device.dm_area_words, 30'000U);
    EXPECT_EQ(device.max_gap_words, 8);
    EXPECT_EQ(device.max_attempts, 3);
    EXPECT_EQ(device.retry_delay, 0ms);
    EXPECT_THAT(device.retryable_end_codes, ElementsAre(0x0201, 0x0A0B));

    Device routed;
    routed.plc = "{ network: 3, node: 254, unit: 16 }";
    routed.gateway = "{ network: 127, node: 1, unit: 251 }";
    const auto route = only_device(with_device(routed));
    EXPECT_EQ(route.plc, (FinsNodeAddress{.network = 3, .node = 254, .unit = 16}));
    EXPECT_EQ(route.gateway, (FinsNodeAddress{.network = 127, .node = 1, .unit = 251}));
}

TEST(FinsConfig, SameNodeNumberOnDifferentNetworksIsAllowed)
{
    Device device;
    device.plc = "{ network: 1, node: 10 }";
    device.gateway = "{ network: 2, node: 10 }";
    EXPECT_NO_THROW(static_cast<void>(parse_config(with_device(device))));
}

TEST(FinsConfig, ReadsEveryPointTypeAndOption)
{
    Device device;
    device.points = {
        Point{.tag = "a", .dm_address = "0", .type = "int16", .extra = "scale: 0.1\nunit: bar"},
        Point{.tag = "b",
              .dm_address = "32766",
              .type = "float32",
              .extra = "word_order: low_word_first\nscale: -2.5"},
        Point{.tag = "c",
              .dm_address = "100",
              .type = "uint32",
              .extra = "word_order: high_word_first"},
        Point{.tag = "d",
              .dm_address = "100",
              .type = "int32",
              .extra = "word_order: low_word_first"},
        Point{.tag = "e", .dm_address = "32767", .type = "bool", .extra = "bit: 15"},
        Point{.tag = "f", .dm_address = "5", .type = "bool", .extra = "bit: 0"},
    };
    const auto points = only_device(with_device(device)).points;
    ASSERT_THAT(points, SizeIs(6));
    EXPECT_EQ(points[0].type, FinsDataType::Int16);
    EXPECT_EQ(points[0].scale, std::optional{0.1});
    EXPECT_EQ(points[0].unit, "bar");
    EXPECT_EQ(points[1], (FinsPointConfig{.asset = "site01.line01.press03",
                                          .tag = "b",
                                          .unit = "",
                                          .dm_address = 32'766,
                                          .type = FinsDataType::Float32,
                                          .word_order = FinsWordOrder::LowWordFirst,
                                          .bit = std::nullopt,
                                          .scale = -2.5}));
    EXPECT_EQ(points[2].word_order, std::optional{FinsWordOrder::HighWordFirst});
    EXPECT_EQ(points[3].type, FinsDataType::Int32);
    EXPECT_EQ(points[4].bit, std::optional<std::uint8_t>{15});
    EXPECT_EQ(points[5].bit, std::optional<std::uint8_t>{0});
}

TEST(FinsConfig, LoadsTheFinsExampleFile)
{
    const auto config = load_config_file(IEG_FINS_EXAMPLE_CONFIG_PATH);
    EXPECT_FALSE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, IsEmpty());
    ASSERT_THAT(config.fins.devices, SizeIs(1));
    const auto& device = config.fins.devices[0];
    EXPECT_EQ(device.source_id, "line1-cj2h");
    EXPECT_EQ(device.host, "192.0.2.10");
    EXPECT_EQ(device.plc.node, 10);
    EXPECT_EQ(device.gateway.node, 20);
    EXPECT_EQ(device.timeout, 500ms);
    EXPECT_EQ(device.max_words_per_read, 999);
    EXPECT_EQ(device.dm_area_words, 32'768U);
    ASSERT_THAT(device.points, SizeIs(6));
    EXPECT_EQ(device.points[3].type, FinsDataType::Float32);
    EXPECT_EQ(device.points[3].word_order, std::optional{FinsWordOrder::LowWordFirst});
    EXPECT_EQ(device.points[5].bit, std::optional<std::uint8_t>{15});
}

// The Compose demo and the process-level test (scripts/fins/process-integration-test.sh) poll the
// FINS simulator with this file; its points follow fins-simulator/README.md.
TEST(FinsConfig, LoadsTheFinsDemoFile)
{
    const auto config = load_config_file(IEG_FINS_DEMO_CONFIG_PATH);
    EXPECT_FALSE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, IsEmpty());
    ASSERT_THAT(config.fins.devices, SizeIs(1));
    const auto& device = config.fins.devices[0];
    EXPECT_EQ(device.source_id, "press03-cj2");
    EXPECT_EQ(device.host, "fins-simulator");
    EXPECT_EQ(device.port, 9600);
    EXPECT_EQ(device.local_port, 0);
    EXPECT_EQ(device.plc.node, 10);
    EXPECT_EQ(device.gateway.node, 20);
    EXPECT_EQ(device.poll_interval, 1000ms);
    EXPECT_EQ(device.timeout, 500ms);
    EXPECT_EQ(device.max_gap_words, 0);
    ASSERT_THAT(device.points, SizeIs(10));
    // Both word orders, signed and unsigned 32-bit types, and bits 0, 1 and 15 of one word.
    EXPECT_EQ(device.points[2].dm_address, 29003);
    EXPECT_EQ(device.points[2].type, FinsDataType::UInt32);
    EXPECT_EQ(device.points[2].word_order, std::optional{FinsWordOrder::LowWordFirst});
    EXPECT_EQ(device.points[4].type, FinsDataType::Int32);
    EXPECT_EQ(device.points[4].word_order, std::optional{FinsWordOrder::HighWordFirst});
    EXPECT_EQ(device.points[7].dm_address, 29010);
    EXPECT_EQ(device.points[7].bit, std::optional<std::uint8_t>{15});
    EXPECT_EQ(device.points[9].type, FinsDataType::Float32);
    EXPECT_EQ(device.points[9].word_order, std::optional{FinsWordOrder::HighWordFirst});
}

TEST(FinsConfig, ExistingExamplesHaveNoFinsDevices)
{
    EXPECT_THAT(load_config_file(IEG_EXAMPLE_CONFIG_PATH).fins.devices, IsEmpty());
    EXPECT_THAT(load_config_file(IEG_MIXED_EXAMPLE_CONFIG_PATH).fins.devices, IsEmpty());
}

TEST(FinsConfig, CombinesWithOpcUaAndModbus)
{
    const std::string yaml = std::string{kMqtt} +
                             "opcua:\n"
                             "  endpoint: \"opc.tcp://localhost:4840\"\n"
                             "  subscription_interval_ms: 1000\n"
                             "assets:\n"
                             "  - asset: site01.line01.press01\n"
                             "    nodes:\n"
                             "      - node_id: \"ns=2;s=Press01.Pressure\"\n"
                             "        tag: pressure\n"
                             "modbus:\n"
                             "  devices:\n"
                             "    - source_id: press-plc\n"
                             "      host: plc\n"
                             "      unit_id: 1\n"
                             "      points:\n"
                             "        - asset: site01.line01.press02\n"
                             "          tag: pressure\n"
                             "          table: holding_registers\n"
                             "          offset: 0\n"
                             "          type: uint16\n" +
                             fins_section({Device{}});
    const auto config = parse_config(yaml);
    EXPECT_TRUE(config.opcua.has_value());
    EXPECT_THAT(config.modbus.devices, SizeIs(1));
    EXPECT_THAT(config.fins.devices, SizeIs(1));
}

TEST(FinsConfig, SeveralDevicesMayShareTheEphemeralLocalPort)
{
    Device second;
    second.source_id = "line2-cj2m";
    second.points[0].tag = "temperature";
    second.extra = "local_port: 0";
    Device first;
    first.extra = "local_port: 0";
    EXPECT_THAT(parse_config(fins_only({first, second})).fins.devices, SizeIs(2));
}

// ---- Device validation -------------------------------------------------------------------------

TEST(FinsConfig, RequiresNodeAddresses)
{
    Device no_plc;
    no_plc.plc = "{ network: 0 }";
    EXPECT_THAT(errors_for(with_device(no_plc)),
                single_error("fins.devices[0].plc", "missing required key 'node'"));

    const auto yaml = without_line(with_device(Device{}), "      gateway: { node: 20 }");
    EXPECT_THAT(errors_for(yaml),
                single_error("fins.devices[0]", "missing required key 'gateway'"));
}

TEST(FinsConfig, RejectsInvalidNodeAddresses)
{
    const auto error_for_plc = [](std::string plc) {
        Device device;
        device.plc = std::move(plc);
        return errors_for(with_device(device));
    };
    EXPECT_THAT(error_for_plc("{ node: 0 }"),
                single_error("fins.devices[0].plc.node", "between 1 and 254"));
    EXPECT_THAT(error_for_plc("{ node: 255 }"),
                single_error("fins.devices[0].plc.node", "between 1 and 254"));
    EXPECT_THAT(error_for_plc("{ node: 10, network: 128 }"),
                single_error("fins.devices[0].plc.network", "between 0 (local network) and 127"));
    EXPECT_THAT(error_for_plc("{ node: 10, unit: 256 }"),
                single_error("fins.devices[0].plc.unit", "between 0 and 255"));
    EXPECT_THAT(error_for_plc("{ node: 10, port: 1 }"),
                single_error("fins.devices[0].plc", "unknown key 'port'"));
    EXPECT_THAT(error_for_plc("10"), single_error("fins.devices[0].plc", "expected a mapping"));
}

TEST(FinsConfig, GatewayMustBeAnotherNodeThanThePlc)
{
    Device device;
    device.gateway = "{ node: 10 }";
    EXPECT_THAT(errors_for(with_device(device)),
                single_error("fins.devices[0].gateway", "different FINS node than plc"));
}

TEST(FinsConfig, RejectsInvalidPortsAndDuplicateLocalPorts)
{
    EXPECT_THAT(errors_for(with_device_extra("port: 0")),
                single_error("fins.devices[0].port", "between 1 and 65535"));
    EXPECT_THAT(errors_for(with_device_extra("local_port: 65536")),
                single_error("fins.devices[0].local_port", "between 0 (ephemeral) and 65535"));
    Device first;
    first.extra = "local_port: 9600";
    Device second = first;
    second.source_id = "line2-cj2m";
    second.points[0].tag = "temperature";
    EXPECT_THAT(errors_for(fins_only({first, second})),
                single_error("fins.devices[1].local_port",
                             "local_port 9600 is used by more than one FINS device"));
}

TEST(FinsConfig, TimeoutMustNotExceedThePollInterval)
{
    EXPECT_THAT(errors_for(with_device_extra("poll_interval_ms: 500\ntimeout_ms: 501")),
                single_error("fins.devices[0].timeout_ms", "must not exceed poll_interval_ms"));
}

TEST(FinsConfig, RejectsLimitsOutsideTheCj2Defaults)
{
    EXPECT_THAT(errors_for(with_device_extra("max_words_per_read: 0")),
                single_error("fins.devices[0].max_words_per_read", "between 1 and 999"));
    EXPECT_THAT(errors_for(with_device_extra("max_words_per_read: 1000")),
                single_error("fins.devices[0].max_words_per_read", "between 1 and 999"));
    EXPECT_THAT(errors_for(with_device_extra("dm_area_words: 0")),
                single_error("fins.devices[0].dm_area_words", "between 1 and 65536"));
    EXPECT_THAT(errors_for(with_device_extra("dm_area_words: 65537")),
                single_error("fins.devices[0].dm_area_words", "between 1 and 65536"));
    EXPECT_THAT(errors_for(with_device_extra("max_gap_words: 999")),
                single_error("fins.devices[0].max_gap_words", "between 0 and 998"));
}

TEST(FinsConfig, RejectsInvalidRetrySettings)
{
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  max_attempts: 0")),
                single_error("fins.devices[0].retry.max_attempts", "between 1 and 5"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  max_attempts: 6")),
                single_error("fins.devices[0].retry.max_attempts", "between 1 and 5"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  retry_delay_ms: 5001")),
                single_error("fins.devices[0].retry.retry_delay_ms", "between 0 and 5000"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  attempts: 2")),
                single_error("fins.devices[0].retry", "unknown key 'attempts'"));
    EXPECT_THAT(errors_for(with_device_extra("retry: 2")),
                single_error("fins.devices[0].retry", "expected a mapping"));
    EXPECT_THAT(errors_for(with_device_extra("retry:\n  retryable_end_codes: \"0x0201\"")),
                single_error("fins.devices[0].retry.retryable_end_codes", "expected a sequence"));
}

TEST(FinsConfig, RetryableEndCodesMustBeNonzeroFourDigitHex)
{
    for (const std::string code : {"\"1234\"", "\"0x123\"", "\"0x12345\"", "\"0x0000\"",
                                   "\"0xZZZZ\"", "\"0x-123\"", "4660", "{ code: 1 }"}) {
        EXPECT_THAT(errors_for(with_device_extra("retry:\n  retryable_end_codes: [" + code + "]")),
                    single_error("fins.devices[0].retry.retryable_end_codes[0]",
                                 "nonzero FINS end code written as 0x and four hex digits"))
            << code;
    }
    EXPECT_THAT(
        errors_for(with_device_extra("retry:\n  retryable_end_codes: [\"0x0201\", \"0X0201\"]")),
        single_error("fins.devices[0].retry.retryable_end_codes[1]", "duplicate end code 0x0201"));
}

TEST(FinsConfig, RejectsUnknownKeysAndMissingDevices)
{
    EXPECT_THAT(errors_for(with_device_extra("unit_id: 1")),
                single_error("fins.devices[0]", "unknown key 'unit_id'"));
    EXPECT_THAT(errors_for(std::string{kMqtt} + "fins:\n  devices: []\n"),
                single_error("fins.devices", "must contain at least one device"));
    EXPECT_THAT(errors_for(std::string{kMqtt} + "fins: {}\n"),
                single_error("fins", "missing required key 'devices'"));
    EXPECT_THAT(errors_for(std::string{kMqtt} + "fins:\n  devices: []\n  polling: 1\n"),
                ElementsAre(HasSubstr("unknown key 'polling'"),
                            HasSubstr("must contain at least one device")));
}

// ---- Source IDs and tags across sources
// -----------------------------------------------------------

TEST(FinsConfig, SourceIdsAreValidatedAndUniqueAcrossModbusAndFins)
{
    Device reserved;
    reserved.source_id = "opcua-main";
    EXPECT_THAT(errors_for(with_device(reserved)),
                single_error("fins.devices[0].source_id", "reserved for the OPC UA source"));
    Device invalid;
    invalid.source_id = "Line1";
    EXPECT_THAT(errors_for(with_device(invalid)),
                single_error("fins.devices[0].source_id", "is invalid"));

    const std::string yaml = std::string{kMqtt} +
                             "modbus:\n"
                             "  devices:\n"
                             "    - source_id: line1-cj2h\n"
                             "      host: plc\n"
                             "      unit_id: 1\n"
                             "      points:\n"
                             "        - asset: site01.line01.press02\n"
                             "          tag: pressure\n"
                             "          table: holding_registers\n"
                             "          offset: 0\n"
                             "          type: uint16\n" +
                             fins_section({Device{}});
    EXPECT_THAT(errors_for(yaml),
                single_error("fins.devices[0].source_id", "duplicate source_id 'line1-cj2h'"));
}

TEST(FinsConfig, AssetTagPairsAreUniqueAcrossEverySource)
{
    const Device first;
    Device second;
    second.source_id = "line2-cj2m";
    EXPECT_THAT(errors_for(fins_only({first, second})),
                single_error("fins.devices[1].points[0].tag",
                             "duplicate tag 'pressure' for asset 'site01.line01.press03'"));
}

TEST(FinsConfig, MessagesForMissingSourcesMentionFins)
{
    EXPECT_THAT(errors_for(""), ElementsAre(HasSubstr("fins")));
    EXPECT_THAT(errors_for(std::string{kMqtt}),
                ElementsAre(AllOf(HasSubstr("no acquisition source configured"),
                                  HasSubstr("'fins' (Omron FINS/UDP)"))));
}

// ---- Point validation
// ----------------------------------------------------------------------------

TEST(FinsConfig, RequiresAValidDecimalDmAddress)
{
    const auto yaml = without_line(with_point(Point{}), "          dm_address: 29001");
    EXPECT_THAT(errors_for(yaml),
                single_error("fins.devices[0].points[0]", "missing required key 'dm_address'"));

    for (const std::string address : {"65536", "-1", "D29001", "\"29001\"", "0x7149"}) {
        Point point;
        point.dm_address = address;
        EXPECT_THAT(errors_for(with_point(point)),
                    single_error("fins.devices[0].points[0].dm_address",
                                 "decimal DM word number between 0 and 65535"))
            << address;
    }
}

TEST(FinsConfig, RejectsUnknownTypesAndKeys)
{
    Point bcd;
    bcd.type = "bcd16";
    EXPECT_THAT(errors_for(with_point(bcd)),
                single_error("fins.devices[0].points[0].type",
                             "expected one of: bool, uint16, int16, uint32, int32, float32"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "offset: 3")),
                single_error("fins.devices[0].points[0]", "unknown key 'offset'"));
}

TEST(FinsConfig, WordOrderIsRequiredExactlyForThirtyTwoBitTypes)
{
    for (const std::string type : {"uint32", "int32", "float32"}) {
        EXPECT_THAT(errors_for(with_point_extra(type, "# none")),
                    single_error("fins.devices[0].points[0]",
                                 "missing required key 'word_order' for 32-bit type"))
            << type;
    }
    EXPECT_THAT(
        errors_for(with_point_extra("uint16", "word_order: high_word_first")),
        single_error("fins.devices[0].points[0].word_order", "only valid for 32-bit types"));
    EXPECT_THAT(errors_for(with_point_extra("float32", "word_order: abcd")),
                single_error("fins.devices[0].points[0].word_order",
                             "expected one of: high_word_first, low_word_first"));
}

TEST(FinsConfig, BitIsRequiredExactlyForBool)
{
    EXPECT_THAT(errors_for(with_point_extra("bool", "# none")),
                single_error("fins.devices[0].points[0]", "missing required key 'bit'"));
    EXPECT_THAT(errors_for(with_point_extra("bool", "bit: 16")),
                single_error("fins.devices[0].points[0].bit", "between 0 and 15"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "bit: 3")),
                single_error("fins.devices[0].points[0].bit", "only valid for type 'bool'"));
    EXPECT_THAT(
        errors_for(with_point_extra("bool", "bit: 3\nword_order: low_word_first")),
        single_error("fins.devices[0].points[0].word_order", "only valid for 32-bit types"));
}

TEST(FinsConfig, ScaleMustBeFiniteNonZeroAndNotForBool)
{
    EXPECT_THAT(errors_for(with_point_extra("bool", "bit: 0\nscale: 2")),
                single_error("fins.devices[0].points[0].scale", "not valid for type 'bool'"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "scale: 0")),
                single_error("fins.devices[0].points[0].scale", "finite, non-zero number"));
    EXPECT_THAT(errors_for(with_point_extra("uint16", "scale: .inf")),
                single_error("fins.devices[0].points[0].scale", "finite, non-zero number"));
}

TEST(FinsConfig, PointsMustLieInsideTheConfiguredDmArea)
{
    Point last_word;
    last_word.dm_address = "32767";
    last_word.type = "uint32";
    last_word.extra = "word_order: high_word_first";
    EXPECT_THAT(errors_for(with_point(last_word)),
                single_error("fins.devices[0].points[0].dm_address",
                             "needs D32767..D32768, beyond the DM area D0..D32767"));

    Device small_area;
    small_area.extra = "dm_area_words: 100";
    small_area.points[0].dm_address = "100";
    EXPECT_THAT(errors_for(with_device(small_area)),
                single_error("fins.devices[0].points[0].dm_address",
                             "beyond the DM area D0..D99 (dm_area_words 100)"));
    small_area.points[0].dm_address = "99";
    EXPECT_NO_THROW(static_cast<void>(parse_config(with_device(small_area))));

    Device one_word_reads;
    one_word_reads.extra = "max_words_per_read: 1";
    one_word_reads.points[0].type = "int32";
    one_word_reads.points[0].extra = "word_order: low_word_first";
    EXPECT_THAT(errors_for(with_device(one_word_reads)),
                single_error("fins.devices[0].points[0].dm_address",
                             "needs 2 words in one read, but max_words_per_read is 1"));
}

TEST(FinsConfig, ReportsEveryProblemAtOnce)
{
    Device device;
    device.plc = "{ node: 0 }";
    device.extra = "port: 0";
    device.points = {Point{.tag = "a", .dm_address = "70000"},
                     Point{.tag = "b", .type = "float32"}};
    EXPECT_THAT(errors_for(with_device(device)), SizeIs(4));
}

} // namespace
} // namespace ieg::config
