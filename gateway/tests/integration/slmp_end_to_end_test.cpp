// End-to-end over SLMP: three independent processes -- the Python SLMP PLC simulator
// (slmp-simulator/), a real Mosquitto broker and the real gateway executable -- observed only
// from outside: MQTT messages through a subscriber on the broker, and the processes' logs.
// Skipped unless IEG_SIMULATOR_PYTHON (any Python >= 3.12; the SLMP simulator needs only the
// standard library) and IEG_MOSQUITTO are set; with IEG_REQUIRE_INTEGRATION=1 they must be.

#include "integration/gateway_process.hpp"
#include "integration/mosquitto_process.hpp"
#include "integration/mqtt_test_subscriber.hpp"
#include "integration/simulator_process.hpp"
#include "integration/slmp_simulator_process.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ieg::testing {
namespace {

using namespace std::chrono_literals;
using nlohmann::json;

constexpr std::string_view kTopicPrefix = "industrial/site01/line02/filler01/";
constexpr std::string_view kSourceId = "line2-filler";

std::string topic_of(std::string_view tag)
{
    return std::string{kTopicPrefix} + std::string{tag};
}

// The simulator's register map (slmp-simulator/README.md), as gateway points.
struct PointSpec
{
    std::string tag;
    std::string unit;
    std::string yaml; // d_address, type and options
};

const std::vector<PointSpec>& simulator_points()
{
    static const std::vector<PointSpec> points{
        {"state", "", "d_address: 100, type: uint16"},
        {"temperature", "degC", "d_address: 101, type: int16, scale: 0.1"},
        {"bottle_count", "units", "d_address: 102, type: uint32, word_order: low_word_first"},
        {"fill_volume", "ml", "d_address: 104, type: float32, word_order: low_word_first"},
        {"running", "", "d_address: 200, type: bool, bit: 0"},
        {"alarm", "", "d_address: 200, type: bool, bit: 15"},
        {"line_speed_delta", "1/min", "d_address: 300, type: int32, word_order: high_word_first"},
        {"nozzle_pressure", "bar", "d_address: 302, type: float32, word_order: high_word_first"},
        {"heartbeat", "", "d_address: 400, type: uint16"},
    };
    return points;
}

std::set<std::string> simulator_topics()
{
    std::set<std::string> topics;
    for (const auto& point : simulator_points()) {
        topics.insert(topic_of(point.tag));
    }
    return topics;
}

struct DeviceTiming
{
    int poll_interval_ms{200};
    int timeout_ms{200};
};

std::string gateway_config(std::uint16_t mqtt_port, std::uint16_t plc_port, DeviceTiming timing,
                           const std::string& extra_device_keys = {},
                           const std::string& extra_points = {})
{
    std::ostringstream yaml;
    yaml << "mqtt:\n  host: \"127.0.0.1\"\n  port: " << mqtt_port << "\n  qos: 1\n"
         << "  topic_prefix: \"industrial\"\n  client_id: \"ieg-slmp-e2e-gateway\"\n"
         << "runtime:\n  queue_capacity: 1000\n  shutdown_drain_timeout_ms: 2000\n"
         << "slmp:\n  devices:\n"
         << "    - source_id: \"" << kSourceId << "\"\n"
         << "      host: \"127.0.0.1\"\n"
         << "      port: " << plc_port << "\n"
         << "      poll_interval_ms: " << timing.poll_interval_ms << "\n"
         << "      timeout_ms: " << timing.timeout_ms << "\n"
         << "      connect_timeout_ms: 500\n"
         << extra_device_keys << "      points:\n";
    for (const auto& point : simulator_points()) {
        yaml << R"(        - {asset: "site01.line02.filler01", tag: ")" << point.tag
             << "\", unit: \"" << point.unit << "\", " << point.yaml << "}\n";
    }
    yaml << extra_points;
    return yaml.str();
}

// Checks one payload against the simulator model: metadata of every SLMP point, and the value
// (exact for constants, within the model's domain for changing registers).
::testing::AssertionResult valid_payload(const std::string& topic, const std::string& payload)
{
    const auto message = json::parse(payload, nullptr, false);
    if (message.is_discarded()) {
        return ::testing::AssertionFailure() << topic << ": payload is not JSON: " << payload;
    }
    const auto fail = [&] {
        return ::testing::AssertionFailure() << topic << ": unexpected payload " << payload;
    };
    const auto tag = topic.substr(kTopicPrefix.size());
    const auto spec = std::ranges::find(simulator_points(), tag, &PointSpec::tag);
    if (spec == simulator_points().end() ||
        message.value("asset", "") != "site01.line02.filler01" || message.value("tag", "") != tag ||
        message.value("unit", "?") != spec->unit || message.value("protocol", "") != "slmp_tcp" ||
        message.value("quality", "") != "GOOD" || !message.contains("source_timestamp") ||
        !message["source_timestamp"].is_null() || !message["edge_timestamp"].is_string() ||
        !message.contains("value")) {
        return fail();
    }
    const auto& value = message["value"];
    bool ok = false;
    if (tag == "temperature") {
        ok = value.is_number_float() && value.get<double>() == -12.5;
    } else if (tag == "line_speed_delta") {
        ok = value.is_number_integer() && value.get<std::int64_t>() == -3500;
    } else if (tag == "nozzle_pressure") {
        ok = value.is_number_float() && value.get<double>() == 2.5;
    } else if (tag == "state") {
        ok = value == json(1) || value == json(2);
    } else if (tag == "bottle_count") {
        ok = value.is_number_unsigned() && value.get<std::uint64_t>() >= 100'000;
    } else if (tag == "fill_volume") {
        ok = value.is_number_float() &&
             (value.get<double>() == 500.25 || value.get<double>() == 0.0);
    } else if (tag == "running" || tag == "alarm") {
        ok = value.is_boolean();
    } else if (tag == "heartbeat") {
        ok = value.is_number_unsigned();
    }
    return ok ? ::testing::AssertionSuccess() : fail();
}

// Latest payload per topic of `topics`, collected until all arrived or `timeout` passed.
std::map<std::string, std::string> collect_latest(MqttTestSubscriber& subscriber,
                                                  const std::set<std::string>& topics,
                                                  std::chrono::milliseconds timeout)
{
    std::map<std::string, std::string> latest;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (latest.size() < topics.size() && std::chrono::steady_clock::now() < deadline) {
        subscriber.wait_for_messages(subscriber.messages().size() + 1, 200ms);
        for (const auto& message : subscriber.messages()) {
            if (topics.contains(message.topic)) {
                latest[message.topic] = message.payload;
            }
        }
    }
    return latest;
}

// Values of `topic` in arrival order, from message index `from` on.
std::vector<json> values_of(const std::vector<MqttTestSubscriber::Message>& messages,
                            const std::string& topic, std::size_t from = 0)
{
    std::vector<json> values;
    for (std::size_t i = from; i < messages.size(); ++i) {
        if (messages[i].topic == topic) {
            const auto message = json::parse(messages[i].payload, nullptr, false);
            if (!message.is_discarded()) {
                values.push_back(message["value"]);
            }
        }
    }
    return values;
}

// Waits until at least `count` messages on `topic` arrived after message index `from`.
bool wait_for_topic(MqttTestSubscriber& subscriber, const std::string& topic, std::size_t from,
                    std::size_t count, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (values_of(subscriber.messages(), topic, from).size() < count) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        subscriber.wait_for_messages(subscriber.messages().size() + 1, 200ms);
    }
    return true;
}

// Every message is on a simulator topic, a valid point of the model, QoS 1 and not retained.
::testing::AssertionResult all_valid(const std::vector<MqttTestSubscriber::Message>& messages)
{
    for (const auto& message : messages) {
        if (!simulator_topics().contains(message.topic)) {
            return ::testing::AssertionFailure() << "unexpected topic " << message.topic;
        }
        if (auto valid = valid_payload(message.topic, message.payload); !valid) {
            return valid;
        }
        if (message.qos != 1 || message.retained) {
            return ::testing::AssertionFailure()
                   << message.topic << ": QoS " << message.qos << ", retained " << message.retained;
        }
    }
    return ::testing::AssertionSuccess();
}

// At least 10 integer values, never decreasing, and the last above the first.
::testing::AssertionResult advances(const std::vector<json>& values)
{
    if (values.size() < 10) {
        return ::testing::AssertionFailure() << "only " << values.size() << " values";
    }
    for (std::size_t i = 1; i < values.size(); ++i) {
        if (values[i - 1].get<std::uint64_t>() > values[i].get<std::uint64_t>()) {
            return ::testing::AssertionFailure() << values[i - 1] << " before " << values[i];
        }
    }
    if (values.front().get<std::uint64_t>() >= values.back().get<std::uint64_t>()) {
        return ::testing::AssertionFailure() << "no progress: " << values.front();
    }
    return ::testing::AssertionSuccess();
}

// No connection loss and no failed read in the gateway log.
::testing::AssertionResult no_failures(const std::string& log)
{
    for (const char* fragment : {"state=Disconnected", "event=no_value_updates"}) {
        if (log.find(fragment) != std::string::npos) {
            return ::testing::AssertionFailure() << "log contains '" << fragment << "':\n" << log;
        }
    }
    return ::testing::AssertionSuccess();
}

// Waits until `log` contains `fragment` more than `previous` times.
bool wait_for_more(const std::filesystem::path& log, const std::string& fragment,
                   std::size_t previous, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (count_of(read_file(log), fragment) <= previous) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(50ms);
    }
    return true;
}

class SlmpGatewayEndToEnd : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const auto python = SimulatorProcess::python_from_environment();
        const auto mosquitto = MosquittoProcess::binary_from_environment();
        if (!python || !mosquitto) {
            if (integration_required()) {
                FAIL() << "IEG_SIMULATOR_PYTHON or IEG_MOSQUITTO is not set but "
                          "IEG_REQUIRE_INTEGRATION=1";
            }
            GTEST_SKIP() << "IEG_SIMULATOR_PYTHON and IEG_MOSQUITTO are required";
        }
        python_ = *python;
        directory_ = std::filesystem::temp_directory_path() /
                     ("ieg-slmp-e2e-" + std::to_string(::getpid()) + "-" +
                      ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::create_directories(directory_);
        broker_ = std::make_unique<MosquittoProcess>(*mosquitto, SimulatorProcess::free_port());
        broker_->launch();
        subscriber_ = std::make_unique<MqttTestSubscriber>(
            "tcp://127.0.0.1:" + std::to_string(broker_->port()), "ieg-slmp-e2e-subscriber");
        subscriber_->subscribe("industrial/#");
    }

    void TearDown() override
    {
        subscriber_.reset();
        plc_.reset();
        broker_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    // The simulated PLC (not yet launched), with a 100 ms model tick and `args`.
    SlmpSimulatorProcess& plc(std::vector<std::string> args = {})
    {
        args.insert(args.begin(), {"--tick-ms", "100"});
        plc_ = std::make_unique<SlmpSimulatorProcess>(python_, SimulatorProcess::free_port(),
                                                      std::move(args), directory_ / "plc");
        return *plc_;
    }

    std::filesystem::path write_config(const std::string& yaml)
    {
        const auto path = directory_ / "gateway.yaml";
        std::ofstream{path} << yaml;
        return path;
    }

    std::filesystem::path config_for(DeviceTiming timing = {}, const std::string& device_keys = {},
                                     const std::string& points = {})
    {
        return write_config(
            gateway_config(broker_->port(), plc_->port(), timing, device_keys, points));
    }

    [[nodiscard]] std::filesystem::path gateway_log() const { return directory_ / "gateway.log"; }
    [[nodiscard]] MqttTestSubscriber& subscriber() const { return *subscriber_; }

    // SIGTERM and a clean exit (code 0) within 10 s.
    ::testing::AssertionResult stops_cleanly(GatewayProcess& gateway) const
    {
        gateway.signal(SIGTERM);
        if (gateway.wait_exit(10s) != std::optional<int>{0}) {
            return ::testing::AssertionFailure() << "no clean exit\n" << read_file(gateway_log());
        }
        return ::testing::AssertionSuccess();
    }

private:
    std::string python_;
    std::filesystem::path directory_;
    std::unique_ptr<MosquittoProcess> broker_;
    std::unique_ptr<MqttTestSubscriber> subscriber_;
    std::unique_ptr<SlmpSimulatorProcess> plc_;
};

// ---- Normal operation --------------------------------------------------------------------------

TEST_F(SlmpGatewayEndToEnd, PublishesEveryDRegisterOfThePlcWithSlmpMetadataOverOneConnection)
{
    auto& simulator = plc();
    simulator.launch();
    const auto probes = count_of(simulator.log(), "client_connected"); // readiness checks
    GatewayProcess gateway{config_for(), gateway_log()};

    const auto latest = collect_latest(subscriber(), simulator_topics(), 20s);
    ASSERT_EQ(latest.size(), simulator_topics().size()) << read_file(gateway_log());
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), 0, 10, 10s));
    ASSERT_TRUE(stops_cleanly(gateway));

    // Every message, not only the latest per topic, is a GOOD slmp_tcp point of the model.
    EXPECT_TRUE(all_valid(subscriber().messages()));
    const auto log = read_file(gateway_log());
    EXPECT_TRUE(log_contains(log, {"event=started sources=1",
                                   "event=source_started source_id=line2-filler protocol=slmp_tcp",
                                   "component=slmp_tcp source_id=line2-filler", "state=Connected",
                                   "event=stopped"}));
    EXPECT_TRUE(no_failures(log));
    // One TCP connection for all polls.
    EXPECT_EQ(count_of(simulator.log(), "client_connected") - probes, 1U) << simulator.log();
}

TEST_F(SlmpGatewayEndToEnd, PublishedValuesFollowTheSimulatedPlcOverTime)
{
    plc().launch();
    GatewayProcess gateway{config_for(), gateway_log()};
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), 0, 15, 20s))
        << read_file(gateway_log());
    ASSERT_TRUE(stops_cleanly(gateway));

    // The heartbeat (D400, +1 per 100 ms tick) and the bottle counter (uint32 across two
    // registers, low word first) never go backwards and do advance.
    const auto messages = subscriber().messages();
    EXPECT_TRUE(advances(values_of(messages, topic_of("heartbeat"))));
    EXPECT_TRUE(advances(values_of(messages, topic_of("bottle_count"))));
}

// ---- PLC-reported failures ---------------------------------------------------------------------

TEST_F(SlmpGatewayEndToEnd, EndCodeForARegisterBeyondThePlcRangeIsCountedNotPublished)
{
    // The gateway is told the D range is larger than the PLC's real one (1000 registers): the
    // PLC refuses that block with end code 0xC056 while every other point keeps publishing on
    // the same connection.
    plc({"--d-points", "1000"}).launch();
    GatewayProcess gateway{
        config_for({}, "      d_area_words: 12288\n",
                   "        - {asset: \"site01.line02.filler01\", tag: \"beyond\", unit: \"\", "
                   "d_address: 5000, type: uint16}\n"),
        gateway_log()};
    ASSERT_EQ(collect_latest(subscriber(), simulator_topics(), 20s).size(),
              simulator_topics().size())
        << read_file(gateway_log());
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), 0, 5, 10s));
    ASSERT_TRUE(stops_cleanly(gateway));

    EXPECT_TRUE(values_of(subscriber().messages(), topic_of("beyond")).empty());
    const auto log = read_file(gateway_log());
    EXPECT_TRUE(std::regex_search(
        log, std::regex{R"(event=no_value_updates source_id=line2-filler [^\n]*tag=beyond [^\n]*)"
                        R"(last_status=0x0000C056 diagnostic="slmp_end_code_0xC056")"}))
        << log;
    EXPECT_EQ(log.find("state=Disconnected"), std::string::npos) << log; // the PLC answered
}

// ---- Connection control ------------------------------------------------------------------------

TEST_F(SlmpGatewayEndToEnd, StartsBeforeThePlcAndRecoversFromAPlcPowerCycle)
{
    auto& simulator = plc();
    // The gateway starts first: nothing listens on the PLC port yet.
    GatewayProcess gateway{config_for(), gateway_log()};
    ASSERT_TRUE(wait_for_log(gateway_log(), "state=Disconnected detail=\"connect_failed", 10s))
        << read_file(gateway_log());

    simulator.launch();
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), 0, 3, 20s))
        << read_file(gateway_log());

    // Power loss: the kernel resets the connection; then the PLC is down for a while.
    const auto disconnects = count_of(read_file(gateway_log()), "state=Disconnected");
    simulator.kill();
    ASSERT_TRUE(wait_for_more(gateway_log(), "state=Disconnected", disconnects, 10s))
        << read_file(gateway_log());
    std::this_thread::sleep_for(1s);
    EXPECT_TRUE(gateway.running());

    // Power back: the same gateway process reconnects and publishes again. The restarted model
    // starts its heartbeat at 0 again, so a small value proves the data comes from the new PLC.
    const auto before = subscriber().messages().size();
    simulator.launch();
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), before, 3, 30s))
        << read_file(gateway_log());
    const auto after = values_of(subscriber().messages(), topic_of("heartbeat"), before);
    EXPECT_LT(after.front().get<std::uint64_t>(), 200U);
    ASSERT_TRUE(stops_cleanly(gateway));
    EXPECT_GE(count_of(read_file(gateway_log()), "state=Connected"), 2U)
        << read_file(gateway_log());
}

TEST_F(SlmpGatewayEndToEnd, PlcIdleTimeoutShorterThanThePollIntervalCostsNoData)
{
    // The PLC closes a connection after 300 ms without a request; the gateway polls every
    // second, so it finds the connection closed before every poll. It reconnects at once and
    // repeats the read: no Disconnected state, no failed read, every poll published.
    auto& simulator = plc({"--idle-timeout-ms", "300"});
    simulator.launch();
    GatewayProcess gateway{config_for({.poll_interval_ms = 1000, .timeout_ms = 500}),
                           gateway_log()};
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), 0, 5, 20s))
        << read_file(gateway_log());
    ASSERT_TRUE(stops_cleanly(gateway));

    EXPECT_TRUE(no_failures(read_file(gateway_log())));
    EXPECT_GE(count_of(simulator.log(), "reason=idle for 300 ms"), 4U) << simulator.log();
    EXPECT_TRUE(all_valid(subscriber().messages()));
}

TEST_F(SlmpGatewayEndToEnd, HungPlcTimesOutAndTheGatewayRecoversWhenItAnswersAgain)
{
    auto& simulator = plc();
    simulator.launch();
    GatewayProcess gateway{config_for(), gateway_log()};
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), 0, 3, 20s))
        << read_file(gateway_log());

    // Frozen PLC: TCP stays up (the kernel even accepts new connections), nothing is answered.
    simulator.pause();
    ASSERT_TRUE(wait_for_log(gateway_log(), "state=Disconnected detail=\"timeout: ", 10s))
        << read_file(gateway_log());
    std::this_thread::sleep_for(1s);
    const auto before = subscriber().messages().size();
    simulator.resume();
    ASSERT_TRUE(wait_for_topic(subscriber(), topic_of("heartbeat"), before, 3, 30s))
        << read_file(gateway_log());
    ASSERT_TRUE(stops_cleanly(gateway));
    const auto log = read_file(gateway_log());
    EXPECT_TRUE(log_contains(log, {"component=slmp_tcp", "state=Connected"}));
    // The reads that failed during the freeze were counted (none was published).
    EXPECT_TRUE(log_contains(log, {"event=no_value_updates source_id=line2-filler"}));
}

// ---- Configuration errors ----------------------------------------------------------------------

TEST_F(SlmpGatewayEndToEnd, ConfigurationErrorsStopTheGatewayAtStartupWithExitCode2)
{
    plc().launch();
    auto yaml = gateway_config(1883, 5000, {}, "      d_area_words: 100\n");
    GatewayProcess gateway{write_config(yaml), gateway_log()};
    EXPECT_EQ(gateway.wait_exit(10s), std::optional<int>{2}) << read_file(gateway_log());
    EXPECT_TRUE(log_contains(read_file(gateway_log()),
                             {"event=config_error", "slmp.devices[0].points[1].d_address",
                              "beyond the D range D0..D99 (d_area_words 100)"}));
}

} // namespace
} // namespace ieg::testing
