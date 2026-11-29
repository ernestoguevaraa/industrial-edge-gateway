// End-to-end: the real gateway executable between the real Python OPC UA simulator, a
// deterministic in-process Modbus TCP server and a real Mosquitto broker. Skipped unless both
// IEG_SIMULATOR_PYTHON and IEG_MOSQUITTO are set.

#include "integration/child_process.hpp"
#include "integration/mosquitto_process.hpp"
#include "integration/mqtt_test_subscriber.hpp"
#include "integration/simulator_process.hpp"
#include "integration/tcp_proxy.hpp"
#include "modbus/modbus_test_server.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// POSIX process environment, passed to the spawned gateway.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;

namespace ieg::testing {
namespace {

using namespace std::chrono_literals;

struct ExpectedTag
{
    std::string asset;
    std::string tag;
    std::string unit;
};

// topic -> expected metadata, per configs/gateway.example.yaml.
const std::map<std::string, ExpectedTag>& expected_topics()
{
    static const std::map<std::string, ExpectedTag> topics{
        {"industrial/site01/line01/press01/state", {"site01.line01.press01", "state", ""}},
        {"industrial/site01/line01/press01/pressure", {"site01.line01.press01", "pressure", "bar"}},
        {"industrial/site01/line01/press01/cycle_time",
         {"site01.line01.press01", "cycle_time", "s"}},
        {"industrial/site01/line01/press01/production_count",
         {"site01.line01.press01", "production_count", "units"}},
        {"industrial/site01/line01/oven01/state", {"site01.line01.oven01", "state", ""}},
        {"industrial/site01/line01/oven01/temperature",
         {"site01.line01.oven01", "temperature", "degC"}},
        {"industrial/site01/line01/oven01/production_count",
         {"site01.line01.oven01", "production_count", "units"}},
    };
    return topics;
}

std::string gateway_config(std::uint16_t opcua_port, std::uint16_t mqtt_port, int qos)
{
    std::ostringstream yaml;
    yaml << "opcua:\n  endpoint: \"opc.tcp://127.0.0.1:" << opcua_port << "\"\n"
         << "  subscription_interval_ms: 200\n"
         << "mqtt:\n  host: \"127.0.0.1\"\n  port: " << mqtt_port << "\n  qos: " << qos << "\n"
         << "  topic_prefix: \"industrial\"\n  client_id: \"ieg-e2e-gateway\"\n"
         << "runtime:\n  queue_capacity: 1000\n  shutdown_drain_timeout_ms: 2000\n"
         << "assets:\n";
    std::map<std::string, std::vector<std::pair<std::string, ExpectedTag>>> by_asset;
    for (const auto& [topic, tag] : expected_topics()) {
        by_asset[tag.asset].emplace_back(topic, tag);
    }
    const std::map<std::string, std::string> node_names{{"state", "State"},
                                                        {"pressure", "Pressure"},
                                                        {"cycle_time", "CycleTime"},
                                                        {"production_count", "ProductionCount"},
                                                        {"temperature", "Temperature"}};
    for (const auto& [asset, tags] : by_asset) {
        const std::string machine = asset.ends_with("press01") ? "Press01" : "Oven01";
        yaml << "  - asset: \"" << asset << "\"\n    nodes:\n";
        for (const auto& [topic, tag] : tags) {
            yaml << "      - node_id: \"ns=2;s=Line01." << machine << "." << node_names.at(tag.tag)
                 << "\"\n        tag: \"" << tag.tag << "\"\n        unit: \"" << tag.unit
                 << "\"\n";
        }
    }
    return yaml.str();
}

// Modbus device "compressor-plc" served by the in-process test server: topic -> expected JSON
// value.
const std::map<std::string, nlohmann::json>& expected_modbus_values()
{
    static const std::map<std::string, nlohmann::json> values{
        {"industrial/site01/line01/comp01/outlet_pressure", 7.5}, // holding 0 = 75, scale 0.1
        {"industrial/site01/line01/comp01/running", true},        // coil 0
        {"industrial/site01/line01/comp01/motor_current", 2.5},   // input 0..1, float32 ABCD
    };
    return values;
}

void serve_modbus_values(modbus::testing::ModbusTestServer& server, std::uint16_t pressure_raw)
{
    server.set_holding(0, pressure_raw);
    server.set_coil(0, true);
    server.set_input(0, 0x4020); // 2.5f = 0x40200000
    server.set_input(1, 0x0000);
}

std::string modbus_section(std::uint16_t modbus_port)
{
    std::ostringstream yaml;
    yaml << "modbus:\n  devices:\n"
         << "    - source_id: \"compressor-plc\"\n      host: \"127.0.0.1\"\n      port: "
         << modbus_port << "\n      unit_id: 1\n      poll_interval_ms: 100\n"
         << "      timeout_ms: 100\n      points:\n"
         << "        - {asset: \"site01.line01.comp01\", tag: \"outlet_pressure\", unit: \"bar\", "
            "table: holding_registers, offset: 0, type: uint16, scale: 0.1}\n"
         << "        - {asset: \"site01.line01.comp01\", tag: \"running\", unit: \"\", "
            "table: coils, offset: 0, type: bool}\n"
         << "        - {asset: \"site01.line01.comp01\", tag: \"motor_current\", unit: \"A\", "
            "table: input_registers, offset: 0, type: float32, word_order: high_word_first}\n";
    return yaml.str();
}

// The MQTT part of gateway_config() only (Modbus-only deployments have no opcua/assets).
std::string mqtt_only_config(std::uint16_t mqtt_port)
{
    std::ostringstream yaml;
    yaml << "mqtt:\n  host: \"127.0.0.1\"\n  port: " << mqtt_port << "\n  qos: 1\n"
         << "  topic_prefix: \"industrial\"\n  client_id: \"ieg-e2e-gateway\"\n"
         << "runtime:\n  queue_capacity: 1000\n  shutdown_drain_timeout_ms: 2000\n";
    return yaml.str();
}

// A Modbus point payload: the expected value, protocol modbus_tcp, GOOD, no source timestamp.
::testing::AssertionResult valid_modbus_payload(const std::string& topic,
                                                const std::string& payload)
{
    const auto json = nlohmann::json::parse(payload, nullptr, false);
    if (json.is_discarded()) {
        return ::testing::AssertionFailure() << topic << ": payload is not JSON: " << payload;
    }
    if (json.value("protocol", "") != "modbus_tcp" || json.value("quality", "") != "GOOD" ||
        !json.contains("source_timestamp") || !json["source_timestamp"].is_null() ||
        !json["edge_timestamp"].is_string() ||
        json.value("value", nlohmann::json{}) != expected_modbus_values().at(topic)) {
        return ::testing::AssertionFailure() << topic << ": unexpected payload " << payload;
    }
    return ::testing::AssertionSuccess();
}

// Latest payload per topic of `topics`, collected until all arrived or `timeout` passed.
std::map<std::string, std::string> collect_latest_of(MqttTestSubscriber& subscriber,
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

std::set<std::string> modbus_topics()
{
    std::set<std::string> topics;
    for (const auto& [topic, value] : expected_modbus_values()) {
        topics.insert(topic);
    }
    return topics;
}

// Waits until `topic` carries `value` in a message received after the first `skip` messages.
bool wait_for_value(MqttTestSubscriber& subscriber, std::size_t skip, const std::string& topic,
                    const nlohmann::json& value, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto messages = subscriber.messages();
        for (std::size_t i = skip; i < messages.size(); ++i) {
            if (messages[i].topic != topic) {
                continue;
            }
            const auto json = nlohmann::json::parse(messages[i].payload, nullptr, false);
            if (!json.is_discarded() && json.value("value", nlohmann::json{}) == value) {
                return true;
            }
        }
        subscriber.wait_for_messages(messages.size() + 1, 200ms);
    }
    return false;
}

// Every payload in `latest` satisfies `valid` (topic, payload).
template <typename Validator>
::testing::AssertionResult all_valid(const std::map<std::string, std::string>& latest,
                                     Validator valid)
{
    for (const auto& [topic, payload] : latest) {
        if (auto result = valid(topic, payload); !result) {
            return result;
        }
    }
    return ::testing::AssertionSuccess();
}

// `log` contains every expected fragment.
::testing::AssertionResult log_contains(const std::string& log,
                                        std::initializer_list<const char*> fragments)
{
    for (const char* fragment : fragments) {
        if (log.find(fragment) == std::string::npos) {
            return ::testing::AssertionFailure() << "log lacks '" << fragment << "':\n" << log;
        }
    }
    return ::testing::AssertionSuccess();
}

// No message was published on an OPC UA topic.
::testing::AssertionResult no_opcua_topics(const std::vector<MqttTestSubscriber::Message>& messages)
{
    for (const auto& message : messages) {
        if (expected_topics().contains(message.topic)) {
            return ::testing::AssertionFailure() << "unexpected OPC UA topic " << message.topic;
        }
    }
    return ::testing::AssertionSuccess();
}

// Runs the gateway executable with its output captured to a file.
class GatewayProcess
{
public:
    GatewayProcess(const std::filesystem::path& config, const std::filesystem::path& log)
    {
        std::string binary = IEG_GATEWAY_BINARY;
        std::string config_arg = config.string();
        std::vector<char*> argv{binary.data(), config_arg.data(), nullptr};
        pid_ = spawn_child(argv.data(), environ, log.string());
    }
    ~GatewayProcess()
    {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
    }
    GatewayProcess(const GatewayProcess&) = delete;
    GatewayProcess& operator=(const GatewayProcess&) = delete;
    GatewayProcess(GatewayProcess&&) = delete;
    GatewayProcess& operator=(GatewayProcess&&) = delete;

    void signal(int signum) const { ::kill(pid_, signum); }

    // Exit code if the process exited normally within `timeout`.
    std::optional<int> wait_exit(std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        int status = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (::waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                return WIFEXITED(status) ? std::optional<int>{WEXITSTATUS(status)} : std::nullopt;
            }
            std::this_thread::sleep_for(20ms);
        }
        return std::nullopt;
    }

private:
    pid_t pid_{-1};
};

std::string read_file(const std::filesystem::path& path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        return {};
    }
    std::string content(static_cast<std::size_t>(size), '\0');
    std::ifstream file{path, std::ios::binary};
    file.read(content.data(), static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<std::size_t>(file.gcount()));
    return content;
}

// ---- Store-and-forward helpers ----

std::string persistence_section(const std::filesystem::path& store, bool enabled = true)
{
    return std::format("persistence:\n  enabled: {}\n  path: \"{}\"\n  sync: normal\n",
                       enabled ? "true" : "false", store.string());
}

// Polls the gateway log until it contains `fragment`.
bool wait_for_log(const std::filesystem::path& log, const std::string& fragment,
                  std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (read_file(log).find(fragment) == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(50ms);
    }
    return true;
}

// First number captured by `pattern` in `text`, or -1.
long long first_number(const std::string& text, const std::string& pattern)
{
    std::smatch match;
    const std::regex expression{pattern};
    return std::regex_search(text, match, expression) ? std::stoll(match[1].str()) : -1;
}

// The current UTC time in the payloads' timestamp format, e.g. "2026-11-15T21:49:14.943Z".
std::string utc_now()
{
    return std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now()));
}

// Milliseconds since the Unix epoch of a payload timestamp; -1 if it cannot be parsed.
long long epoch_ms(const std::string& timestamp)
{
    int year = 0;
    unsigned month = 0;
    unsigned day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int millisecond = 0;
    // NOLINTNEXTLINE(cert-err34-c,cppcoreguidelines-pro-type-vararg): fixed, validated format.
    if (std::sscanf(timestamp.c_str(), "%d-%u-%uT%d:%d:%d.%dZ", &year, &month, &day, &hour, &minute,
                    &second, &millisecond) != 7) {
        return -1;
    }
    using namespace std::chrono;
    const auto time =
        sys_days{std::chrono::year{year} / std::chrono::month{month} / std::chrono::day{day}} +
        hours{hour} + minutes{minute} + seconds{second} + milliseconds{millisecond};
    return time_point_cast<milliseconds>(time).time_since_epoch().count();
}

// Per topic, the distinct payloads arrived in non-decreasing source_timestamp order (exact
// duplicates are allowed: at-least-once).
::testing::AssertionResult in_source_order(const std::vector<MqttTestSubscriber::Message>& messages)
{
    std::map<std::string, std::set<std::string>> seen;
    std::map<std::string, std::string> last;
    for (const auto& message : messages) {
        if (!seen[message.topic].insert(message.payload).second) {
            continue;
        }
        const auto json = nlohmann::json::parse(message.payload, nullptr, false);
        if (json.is_discarded() || !json["source_timestamp"].is_string()) {
            continue;
        }
        const auto source = json["source_timestamp"].get<std::string>();
        if (source < last[message.topic]) {
            return ::testing::AssertionFailure()
                   << message.topic << ": " << source << " arrived after " << last[message.topic];
        }
        last[message.topic] = source;
    }
    return ::testing::AssertionSuccess();
}

// Distinct (topic, payload) pairs: every acquired point once, whatever was published twice
// (at-least-once). Each point has its own edge_timestamp, so two points never share a payload.
std::size_t distinct_messages(const std::vector<MqttTestSubscriber::Message>& messages)
{
    std::set<std::pair<std::string, std::string>> distinct;
    for (const auto& message : messages) {
        distinct.emplace(message.topic, message.payload);
    }
    return distinct.size();
}

// Distinct points whose edge_timestamp (the gateway's acquisition time) lies in [from, to].
std::size_t acquired_between(const std::vector<MqttTestSubscriber::Message>& messages,
                             const std::string& from, const std::string& to)
{
    const long long first = epoch_ms(from);
    const long long last = epoch_ms(to);
    std::set<std::pair<std::string, std::string>> distinct;
    for (const auto& message : messages) {
        const auto json = nlohmann::json::parse(message.payload, nullptr, false);
        if (json.is_discarded() || !json["edge_timestamp"].is_string()) {
            continue;
        }
        const long long edge = epoch_ms(json["edge_timestamp"].get<std::string>());
        if (first <= edge && edge <= last) {
            distinct.emplace(message.topic, message.payload);
        }
    }
    return distinct.size();
}

// Of messages[from...]: the first `backlog` were acquired before `stopped_at` (edge timestamp),
// all later ones after it.
::testing::AssertionResult backlog_first(const std::vector<MqttTestSubscriber::Message>& messages,
                                         std::size_t from, const std::string& stopped_at,
                                         std::size_t backlog)
{
    for (std::size_t i = from; i < messages.size(); ++i) {
        const auto json = nlohmann::json::parse(messages[i].payload, nullptr, false);
        const bool old =
            !json.is_discarded() && json["edge_timestamp"].get<std::string>() < stopped_at;
        if (old != (i - from < backlog)) {
            return ::testing::AssertionFailure()
                   << "message " << (i - from) << " after the restart is " << (old ? "old" : "new")
                   << "; expected " << backlog << " old messages first";
        }
    }
    if (messages.size() - from <= backlog) {
        return ::testing::AssertionFailure() << "no new message after the backlog";
    }
    return ::testing::AssertionSuccess();
}

// Latest payload per expected topic, collected until all arrived or `timeout` passed.
std::map<std::string, std::string> collect_latest(MqttTestSubscriber& subscriber,
                                                  std::chrono::milliseconds timeout)
{
    std::map<std::string, std::string> latest;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (latest.size() < expected_topics().size() &&
           std::chrono::steady_clock::now() < deadline) {
        subscriber.wait_for_messages(latest.size() + 1, 500ms);
        for (const auto& message : subscriber.messages()) {
            if (expected_topics().contains(message.topic)) {
                latest[message.topic] = message.payload;
            }
        }
    }
    return latest;
}

::testing::AssertionResult valid_payload(const std::string& topic, const std::string& payload)
{
    const auto json = nlohmann::json::parse(payload, nullptr, false);
    if (json.is_discarded()) {
        return ::testing::AssertionFailure() << topic << ": payload is not JSON: " << payload;
    }
    const auto& expected = expected_topics().at(topic);
    for (const char* key : {"asset", "tag", "value", "unit", "quality", "source_timestamp",
                            "edge_timestamp", "protocol"}) {
        if (!json.contains(key)) {
            return ::testing::AssertionFailure() << topic << ": missing '" << key << "'";
        }
    }
    const std::set<std::string> qualities{"GOOD", "UNCERTAIN", "BAD"};
    if (json["asset"] != expected.asset || json["tag"] != expected.tag ||
        json["unit"] != expected.unit || json["protocol"] != "opcua" ||
        !qualities.contains(json["quality"].get<std::string>()) ||
        !json["source_timestamp"].is_string() || !json["edge_timestamp"].is_string() ||
        json["edge_timestamp"].get<std::string>() < json["source_timestamp"].get<std::string>()) {
        return ::testing::AssertionFailure() << topic << ": unexpected payload " << payload;
    }
    return ::testing::AssertionSuccess();
}

// Runs the gateway until all topics arrived, cuts the proxy, lets the gateway store telemetry
// for 3 s and stops it with SIGTERM (exit code 0 expected).
::testing::AssertionResult run_until_stored_then_stop(const std::filesystem::path& config,
                                                      const std::filesystem::path& log,
                                                      TcpProxy& proxy,
                                                      MqttTestSubscriber& subscriber)
{
    GatewayProcess gateway{config, log};
    if (collect_latest(subscriber, 30s).size() != expected_topics().size()) {
        return ::testing::AssertionFailure() << "not all topics arrived\n" << read_file(log);
    }
    proxy.set_down(true);
    if (!wait_for_log(log, "event=store_forward_enter", 15s)) {
        return ::testing::AssertionFailure() << "no store_forward_enter\n" << read_file(log);
    }
    std::this_thread::sleep_for(3s);
    gateway.signal(SIGTERM);
    if (gateway.wait_exit(10s) != std::optional<int>{0}) {
        return ::testing::AssertionFailure() << "no clean exit\n" << read_file(log);
    }
    return ::testing::AssertionSuccess();
}

class GatewayEndToEnd : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const auto python = SimulatorProcess::python_from_environment();
        const auto mosquitto = MosquittoProcess::binary_from_environment();
        if (!python || !mosquitto) {
            if (ieg::testing::integration_required()) {
                FAIL() << "IEG_SIMULATOR_PYTHON or IEG_MOSQUITTO is not set but "
                          "IEG_REQUIRE_INTEGRATION=1";
            }
            GTEST_SKIP() << "IEG_SIMULATOR_PYTHON and IEG_MOSQUITTO are required";
        }
        simulator_ = std::make_unique<SimulatorProcess>(*python, SimulatorProcess::free_port());
        simulator_->launch();
        broker_ = std::make_unique<MosquittoProcess>(*mosquitto, SimulatorProcess::free_port());
        broker_->launch();
        directory_ = std::filesystem::temp_directory_path() /
                     ("ieg-e2e-" + std::to_string(::getpid()) + "-" +
                      ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::create_directories(directory_);
    }

    void TearDown() override
    {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    std::filesystem::path write_config(int qos)
    {
        return write_file(gateway_config(opcua_port(), broker_->port(), qos));
    }

    std::filesystem::path write_mixed_config(std::uint16_t modbus_port)
    {
        return write_file(gateway_config(opcua_port(), broker_->port(), 1) +
                          modbus_section(modbus_port));
    }

    std::filesystem::path write_modbus_only_config(std::uint16_t modbus_port)
    {
        return write_file(mqtt_only_config(broker_->port()) + modbus_section(modbus_port));
    }

    std::filesystem::path write_file(const std::string& yaml)
    {
        const auto path = directory_ / "gateway.yaml";
        std::ofstream{path} << yaml;
        return path;
    }

    [[nodiscard]] std::uint16_t opcua_port() const
    {
        const auto endpoint = simulator_->endpoint();
        return static_cast<std::uint16_t>(std::stoi(endpoint.substr(endpoint.rfind(':') + 1)));
    }

    [[nodiscard]] std::uint16_t broker_port() const { return broker_->port(); }

    [[nodiscard]] std::string broker_uri() const
    {
        return "tcp://127.0.0.1:" + std::to_string(broker_->port());
    }

    [[nodiscard]] const std::filesystem::path& directory() const { return directory_; }

private:
    std::filesystem::path directory_;
    std::unique_ptr<SimulatorProcess> simulator_;
    std::unique_ptr<MosquittoProcess> broker_;
};

TEST_F(GatewayEndToEnd, PublishesEveryConfiguredTagAndShutsDownCleanlyOnSigterm)
{
    MqttTestSubscriber subscriber{broker_uri(), "ieg-e2e-subscriber"};
    subscriber.subscribe("industrial/#");

    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{write_config(1), log};

    // Every configured topic must arrive with a valid payload.
    const auto latest = collect_latest(subscriber, 30s);
    ASSERT_EQ(latest.size(), expected_topics().size()) << read_file(log);
    for (const auto& [topic, payload] : latest) {
        EXPECT_TRUE(valid_payload(topic, payload));
    }

    gateway.signal(SIGTERM);
    EXPECT_EQ(gateway.wait_exit(10s), std::optional<int>{0})
        << "gateway did not exit with code 0 within 10 s\n"
        << read_file(log);

    const auto output = read_file(log);
    for (const char* expected :
         {"event=started", "component=opcua", "component=mqtt", "state=Connected",
          "event=shutdown_requested signal=SIGTERM", "event=stopping", "event=stopped"}) {
        EXPECT_NE(output.find(expected), std::string::npos) << expected << "\n" << output;
    }
}

TEST_F(GatewayEndToEnd, QosOtherThan1FailsAtStartupWithExitCode2)
{
    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{write_config(0), log};
    EXPECT_EQ(gateway.wait_exit(10s), std::optional<int>{2});
    EXPECT_NE(read_file(log).find("mqtt.qos must be 1"), std::string::npos) << read_file(log);
}

TEST_F(GatewayEndToEnd, OpcUaAndModbusPublishThroughOneBrokerAndModbusRecovers)
{
    modbus::testing::ModbusTestServer modbus_server;
    serve_modbus_values(modbus_server, 75);
    MqttTestSubscriber subscriber{broker_uri(), "ieg-e2e-subscriber"};
    subscriber.subscribe("industrial/#");

    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{write_mixed_config(modbus_server.port()), log};

    // MVP 1 OPC UA topics and payloads are unchanged next to the Modbus points.
    const auto opcua = collect_latest(subscriber, 30s);
    ASSERT_EQ(opcua.size(), expected_topics().size()) << read_file(log);
    EXPECT_TRUE(all_valid(opcua, valid_payload));
    const auto modbus = collect_latest_of(subscriber, modbus_topics(), 15s);
    ASSERT_EQ(modbus.size(), expected_modbus_values().size()) << read_file(log);
    EXPECT_TRUE(all_valid(modbus, valid_modbus_payload));

    // Modbus outage: the server stops answering, then answers again with a new value. The same
    // gateway process must time out, reconnect and publish the fresh value.
    modbus_server.set_mode(modbus::testing::ModbusTestServer::Mode::Silent);
    std::this_thread::sleep_for(500ms);
    modbus_server.set_holding(0, 123); // 12.3 bar
    const auto before = subscriber.messages().size();
    modbus_server.set_mode(modbus::testing::ModbusTestServer::Mode::Normal);
    EXPECT_TRUE(wait_for_value(subscriber, before,
                               "industrial/site01/line01/comp01/outlet_pressure", 12.3, 20s))
        << read_file(log);
    EXPECT_GE(modbus_server.accepted(), 2);
    EXPECT_EQ(modbus_server.last_unit_id(), 1);

    gateway.signal(SIGTERM);
    EXPECT_EQ(gateway.wait_exit(10s), std::optional<int>{0}) << read_file(log);
    EXPECT_TRUE(log_contains(read_file(log),
                             {"event=started sources=2", "component=opcua source_id=opcua-main",
                              "component=modbus_tcp source_id=compressor-plc", "state=Disconnected",
                              "detail=\"timeout: ", "event=stopped"}));
}

TEST_F(GatewayEndToEnd, ModbusOnlyConfigurationPublishesAndShutsDownCleanly)
{
    modbus::testing::ModbusTestServer modbus_server;
    serve_modbus_values(modbus_server, 75);
    MqttTestSubscriber subscriber{broker_uri(), "ieg-e2e-subscriber"};
    subscriber.subscribe("industrial/#");

    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{write_modbus_only_config(modbus_server.port()), log};
    const auto modbus = collect_latest_of(subscriber, modbus_topics(), 15s);
    ASSERT_EQ(modbus.size(), expected_modbus_values().size()) << read_file(log);
    EXPECT_TRUE(all_valid(modbus, valid_modbus_payload));
    EXPECT_TRUE(no_opcua_topics(subscriber.messages()));
    gateway.signal(SIGTERM);
    EXPECT_EQ(gateway.wait_exit(10s), std::optional<int>{0}) << read_file(log);
    EXPECT_TRUE(log_contains(read_file(log), {"event=started sources=1"}));
}

// ---- Store-and-forward (MVP 3) -------------------------------------------------------------

// A TCP proxy between gateway and broker simulates the outage, so the subscriber (directly on
// the broker) misses nothing.
TEST_F(GatewayEndToEnd, StoreAndForwardBridgesABrokerOutageWithoutLossOrReordering)
{
    TcpProxy proxy{broker_port()};
    MqttTestSubscriber subscriber{broker_uri(), "ieg-e2e-subscriber"};
    subscriber.subscribe("industrial/#");
    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{write_file(gateway_config(opcua_port(), proxy.port(), 1) +
                                      persistence_section(directory() / "store.db")),
                           log};
    ASSERT_EQ(collect_latest(subscriber, 30s).size(), expected_topics().size()) << read_file(log);

    const auto outage_start = utc_now();
    proxy.set_down(true);
    ASSERT_TRUE(wait_for_log(log, "event=store_forward_enter", 15s)) << read_file(log);
    std::this_thread::sleep_for(3s); // acquisition continues into the store
    const auto outage_end = utc_now();
    proxy.set_down(false);
    ASSERT_TRUE(wait_for_log(log, "event=store_forward_exit", 30s)) << read_file(log);
    std::this_thread::sleep_for(1s); // Direct mode again

    gateway.signal(SIGTERM);
    ASSERT_EQ(gateway.wait_exit(10s), std::optional<int>{0}) << read_file(log);
    const auto output = read_file(log);
    EXPECT_GT(first_number(output, R"(event=store_forward_exit replayed=(\d+))"), 0) << output;
    const auto messages = subscriber.messages();
    EXPECT_TRUE(in_source_order(messages));
    // No loss: every valued point the gateway acquired reached the subscriber (at least once) or,
    // at shutdown, the store. Counted from the gateway's own totals rather than inferred from
    // timestamp gaps, which mostly measure the simulator and OPC UA sampling (the client samples
    // every 200 ms a value that changes every 100 ms, and the acquisition stalls for up to about
    // a second now and then, independently of MQTT).
    const auto received = first_number(output, R"(event=stopped delivered=\d+ received=(\d+))");
    const auto no_value = first_number(output, R"(event=stopped .* no_value=(\d+))");
    const auto left_stored = first_number(output, R"(event=stopped .* backlog_messages=(\d+))");
    ASSERT_GT(received, 0) << output;
    EXPECT_EQ(static_cast<long long>(distinct_messages(messages)) + left_stored,
              received - no_value)
        << output;
    // Acquisition went on during the outage (stored, then replayed) and after it (live again).
    EXPECT_GT(acquired_between(messages, outage_start, outage_end), 0U) << output;
    EXPECT_GT(acquired_between(messages, outage_end, utc_now()), 0U) << output;
}

TEST_F(GatewayEndToEnd, StoredBacklogSurvivesAGatewayRestartAndIsPublishedBeforeNewData)
{
    TcpProxy proxy{broker_port()};
    MqttTestSubscriber subscriber{broker_uri(), "ieg-e2e-subscriber"};
    subscriber.subscribe("industrial/#");
    const auto config = write_file(gateway_config(opcua_port(), proxy.port(), 1) +
                                   persistence_section(directory() / "store.db"));
    const auto first_log = directory() / "first.log";
    ASSERT_TRUE(run_until_stored_then_stop(config, first_log, proxy, subscriber));
    const auto stopped_at = utc_now(); // every point of the first run was acquired before
    const auto first_output = read_file(first_log);
    const auto backlog = first_number(first_output, R"(event=stopped .* backlog_messages=(\d+))");
    ASSERT_GT(backlog, 0) << first_output;
    EXPECT_EQ(first_number(first_output, R"(event=stopped .* shutdown_dropped=(\d+))"), 0);

    proxy.set_down(false);
    const auto before = subscriber.messages().size();
    const auto second_log = directory() / "second.log";
    GatewayProcess second{config, second_log};
    ASSERT_TRUE(wait_for_log(second_log, "event=store_forward_exit", 30s)) << read_file(second_log);
    ASSERT_TRUE(subscriber.wait_for_messages(before + static_cast<std::size_t>(backlog) + 1, 15s));
    second.signal(SIGTERM);
    ASSERT_EQ(second.wait_exit(10s), std::optional<int>{0}) << read_file(second_log);

    EXPECT_TRUE(backlog_first(subscriber.messages(), before, stopped_at,
                              static_cast<std::size_t>(backlog)));
    const auto second_output = read_file(second_log);
    EXPECT_EQ(first_number(second_output, R"(event=store_opened .* backlog_messages=(\d+))"),
              backlog);
    EXPECT_TRUE(
        log_contains(second_output, {"event=store_forward_enter reason=backlog_at_startup"}));
}

TEST_F(GatewayEndToEnd, UnusableStorePathFailsAtStartupWithExitCode2)
{
    const auto missing = directory() / "missing" / "store.db";
    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{
        write_file(gateway_config(opcua_port(), broker_port(), 1) + persistence_section(missing)),
        log};
    EXPECT_EQ(gateway.wait_exit(10s), std::optional<int>{2}) << read_file(log);
    EXPECT_TRUE(log_contains(read_file(log),
                             {"event=startup_validation_failed", "cannot open the message store"}));
    EXPECT_NE(read_file(log).find(missing.string()), std::string::npos);
}

TEST_F(GatewayEndToEnd, DisabledPersistenceCreatesNoStoreFile)
{
    MqttTestSubscriber subscriber{broker_uri(), "ieg-e2e-subscriber"};
    subscriber.subscribe("industrial/#");
    const auto store = directory() / "store.db";
    const auto log = directory() / "gateway.log";
    GatewayProcess gateway{write_file(gateway_config(opcua_port(), broker_port(), 1) +
                                      persistence_section(store, false)),
                           log};
    ASSERT_EQ(collect_latest(subscriber, 30s).size(), expected_topics().size()) << read_file(log);
    gateway.signal(SIGTERM);
    ASSERT_EQ(gateway.wait_exit(10s), std::optional<int>{0}) << read_file(log);
    EXPECT_FALSE(std::filesystem::exists(store));
    const auto output = read_file(log);
    EXPECT_EQ(output.find("persistence="), std::string::npos) << output;
    EXPECT_EQ(output.find("event=store_"), std::string::npos) << output;
}

} // namespace
} // namespace ieg::testing
