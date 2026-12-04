#include "ieg/config/config_loader.hpp"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <initializer_list>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace ieg::config {

namespace {

template <typename Range>
std::string join(const Range& items, std::string_view separator)
{
    std::string result;
    for (const auto& item : items) {
        if (!result.empty()) {
            result += separator;
        }
        result += item;
    }
    return result;
}

std::string child_path(std::string_view parent, std::string_view key)
{
    return parent.empty() ? std::string{key} : std::format("{}.{}", parent, key);
}

std::string_view kind_of(const YAML::Node& node)
{
    switch (node.Type()) {
    case YAML::NodeType::Null:
        return "null";
    case YAML::NodeType::Scalar:
        return "a scalar";
    case YAML::NodeType::Sequence:
        return "a sequence";
    case YAML::NodeType::Map:
        return "a mapping";
    case YAML::NodeType::Undefined:
        break;
    }
    return "nothing";
}

bool is_valid_endpoint(std::string_view endpoint)
{
    constexpr std::string_view scheme = "opc.tcp://";
    if (!endpoint.starts_with(scheme)) {
        return false;
    }
    const auto rest = endpoint.substr(scheme.size());
    return !rest.substr(0, rest.find('/')).empty();
}

bool contains_whitespace(std::string_view text)
{
    return std::ranges::any_of(text, [](unsigned char c) { return std::isspace(c) != 0; });
}

std::optional<std::string_view> topic_prefix_problem(std::string_view prefix)
{
    if (prefix.empty()) {
        return "must not be empty";
    }
    if (prefix.find_first_of("+#") != std::string_view::npos) {
        return "must not contain MQTT wildcards '+' or '#'";
    }
    if (prefix.find('\0') != std::string_view::npos) {
        return "must not contain NUL characters";
    }
    if (prefix.starts_with('$')) {
        return "must not start with '$' (reserved for broker topics)";
    }
    if (prefix.starts_with('/') || prefix.ends_with('/')) {
        return "must not start or end with '/'";
    }
    if (prefix.find("//") != std::string_view::npos) {
        return "must not contain empty topic levels ('//')";
    }
    return std::nullopt;
}

bool is_valid_asset(const std::string& asset)
{
    static const std::regex pattern{R"([a-z0-9_-]+(\.[a-z0-9_-]+){2,})"};
    return std::regex_match(asset, pattern);
}

bool is_valid_tag(const std::string& tag)
{
    static const std::regex pattern{R"([a-z0-9_-]+)"};
    return std::regex_match(tag, pattern);
}

bool is_valid_source_id(const std::string& id)
{
    static const std::regex pattern{R"([a-z0-9][a-z0-9_-]{0,63})"};
    return std::regex_match(id, pattern);
}

template <typename Enum>
struct EnumName
{
    std::string_view name;
    Enum value;
};

constexpr std::array<EnumName<ModbusTable>, 4> kModbusTables{{
    {"coils", ModbusTable::Coils},
    {"discrete_inputs", ModbusTable::DiscreteInputs},
    {"holding_registers", ModbusTable::HoldingRegisters},
    {"input_registers", ModbusTable::InputRegisters},
}};

constexpr std::array<EnumName<ModbusDataType>, 6> kModbusTypes{{
    {"bool", ModbusDataType::Bool},
    {"uint16", ModbusDataType::UInt16},
    {"int16", ModbusDataType::Int16},
    {"uint32", ModbusDataType::UInt32},
    {"int32", ModbusDataType::Int32},
    {"float32", ModbusDataType::Float32},
}};

constexpr std::array<EnumName<ModbusWordOrder>, 2> kModbusWordOrders{{
    {"high_word_first", ModbusWordOrder::HighWordFirst},
    {"low_word_first", ModbusWordOrder::LowWordFirst},
}};

constexpr std::array<EnumName<FinsDataType>, 6> kFinsTypes{{
    {"bool", FinsDataType::Bool},
    {"uint16", FinsDataType::UInt16},
    {"int16", FinsDataType::Int16},
    {"uint32", FinsDataType::UInt32},
    {"int32", FinsDataType::Int32},
    {"float32", FinsDataType::Float32},
}};

constexpr std::array<EnumName<FinsWordOrder>, 2> kFinsWordOrders{{
    {"high_word_first", FinsWordOrder::HighWordFirst},
    {"low_word_first", FinsWordOrder::LowWordFirst},
}};

// FINS limits (docs/MVP4_FINS_DESIGN.md §8): CJ2 defaults are the maximums accepted here.
constexpr std::int64_t kMaxFinsWordsPerRead = 999;
constexpr std::int64_t kMaxFinsDmAreaWords = 65'536;

constexpr std::array<EnumName<SlmpDataType>, 6> kSlmpTypes{{
    {"bool", SlmpDataType::Bool},
    {"uint16", SlmpDataType::UInt16},
    {"int16", SlmpDataType::Int16},
    {"uint32", SlmpDataType::UInt32},
    {"int32", SlmpDataType::Int32},
    {"float32", SlmpDataType::Float32},
}};

constexpr std::array<EnumName<SlmpWordOrder>, 2> kSlmpWordOrders{{
    {"high_word_first", SlmpWordOrder::HighWordFirst},
    {"low_word_first", SlmpWordOrder::LowWordFirst},
}};

// SLMP limits (docs/MVP5_SLMP_DESIGN.md §5, §12): 960 words per Device Read in word units, 3-byte
// device numbers (D0..D16777215), monitoring timer in 250 ms units (1..65535; 0 = wait forever is
// not allowed).
constexpr std::int64_t kMaxSlmpWordsPerRead = 960;
constexpr std::int64_t kMaxSlmpDAreaWords = std::int64_t{1} << 24;
constexpr std::int64_t kSlmpTimerUnitMs = 250;
constexpr std::int64_t kMaxSlmpMonitoringTimerMs = 65'535 * kSlmpTimerUnitMs;

constexpr std::array<EnumName<StoreOverflow>, 2> kStoreOverflows{{
    {"drop_oldest", StoreOverflow::DropOldest},
    {"reject_new", StoreOverflow::RejectNew},
}};

constexpr std::array<EnumName<StoreSync>, 2> kStoreSyncModes{{
    {"full", StoreSync::Full},
    {"normal", StoreSync::Normal},
}};

// persistence.max_bytes limits: at least one small message, at most 1 TiB.
constexpr std::int64_t kMinStoreBytes = 1024;
constexpr std::int64_t kMaxStoreBytes = std::int64_t{1} << 40;
constexpr std::int64_t kMaxStoreMessages = 100'000'000;

template <typename Enum, std::size_t N>
std::string_view name_of(const std::array<EnumName<Enum>, N>& names, Enum value)
{
    const auto* const it = std::ranges::find(names, value, &EnumName<Enum>::value);
    return it == names.end() ? std::string_view{"?"} : it->name;
}

template <typename Enum, std::size_t N>
std::string names_of(const std::array<EnumName<Enum>, N>& names)
{
    std::vector<std::string_view> list;
    list.reserve(N);
    for (const auto& entry : names) {
        list.push_back(entry.name);
    }
    return join(list, ", ");
}

// Syntactic check only; the OPC UA adapter performs the definitive NodeId parsing.
bool is_valid_node_id(const std::string& node_id)
{
    static const std::regex pattern{R"((ns=[0-9]+;|nsu=[^;]+;)?(i=[0-9]+|[sgb]=.+))"};
    return std::regex_match(node_id, pattern);
}

struct ScalarField
{
    std::string value;
    YAML::Mark mark;
};

template <typename T>
struct Marked
{
    T value;
    YAML::Mark mark;
};

struct FirstSeen
{
    std::string path;
    YAML::Mark mark;
};

class Parser
{
public:
    explicit Parser(std::string_view source_name) : source_name_{source_name} {}

    GatewayConfig parse(std::string_view yaml)
    {
        YAML::Node root;
        try {
            root = YAML::Load(std::string{yaml});
        } catch (const YAML::Exception& error) {
            add_error(error.mark, "", std::format("YAML syntax error: {}", error.msg));
            throw ConfigError(std::move(errors_));
        }

        GatewayConfig config = parse_root(root);
        if (!errors_.empty()) {
            throw ConfigError(std::move(errors_));
        }
        return config;
    }

private:
    void add_error(const YAML::Mark& mark, std::string_view path, std::string_view message)
    {
        std::string location{source_name_};
        if (!mark.is_null()) {
            location += std::format(":{}:{}", mark.line + 1, mark.column + 1);
        }
        errors_.push_back(path.empty() ? std::format("{}: {}", location, message)
                                       : std::format("{}: {}: {}", location, path, message));
    }

    bool expect_map(const YAML::Node& node, std::string_view path)
    {
        if (node.IsMap()) {
            return true;
        }
        add_error(node.Mark(), path, std::format("expected a mapping, got {}", kind_of(node)));
        return false;
    }

    bool expect_non_empty_sequence(const YAML::Node& node, std::string_view path,
                                   std::string_view item_name)
    {
        if (!node.IsSequence()) {
            add_error(node.Mark(), path, std::format("expected a sequence, got {}", kind_of(node)));
            return false;
        }
        if (node.size() == 0) {
            add_error(node.Mark(), path, std::format("must contain at least one {}", item_name));
            return false;
        }
        return true;
    }

    void check_keys(const YAML::Node& map, std::string_view path,
                    std::initializer_list<std::string_view> allowed)
    {
        std::set<std::string> seen;
        for (const auto& entry : map) {
            const YAML::Node& key = entry.first;
            if (!key.IsScalar()) {
                add_error(key.Mark(), path, "keys must be scalars");
                continue;
            }
            const std::string& name = key.Scalar();
            if (!seen.insert(name).second) {
                add_error(key.Mark(), path, std::format("duplicate key '{}'", name));
            } else if (std::ranges::find(allowed, name) == allowed.end()) {
                add_error(key.Mark(), path,
                          std::format("unknown key '{}'; expected one of: {}", name,
                                      join(allowed, ", ")));
            }
        }
    }

    std::optional<YAML::Node> field(const YAML::Node& map, std::string_view key,
                                    std::string_view path, bool required)
    {
        YAML::Node node = map[std::string{key}];
        if (node.IsDefined()) {
            return node;
        }
        if (required) {
            add_error(map.Mark(), path, std::format("missing required key '{}'", key));
        }
        return std::nullopt;
    }

    std::optional<ScalarField> read_string(const YAML::Node& map, std::string_view key,
                                           std::string_view path, bool required = true)
    {
        const auto node = field(map, key, path, required);
        if (!node) {
            return std::nullopt;
        }
        if (!node->IsScalar()) {
            add_error(node->Mark(), child_path(path, key),
                      std::format("expected a string, got {}", kind_of(*node)));
            return std::nullopt;
        }
        return ScalarField{.value = node->Scalar(), .mark = node->Mark()};
    }

    std::optional<std::int64_t> read_integer(const YAML::Node& map, std::string_view key,
                                             std::string_view path, std::int64_t min,
                                             std::int64_t max, std::string_view expected,
                                             bool required = true)
    {
        const auto node = field(map, key, path, required);
        if (!node) {
            return std::nullopt;
        }
        const auto key_path = child_path(path, key);
        if (!node->IsScalar()) {
            add_error(node->Mark(), key_path,
                      std::format("expected {}, got {}", expected, kind_of(*node)));
            return std::nullopt;
        }
        const std::string& text = node->Scalar();
        // Quoted scalars carry the "!" tag; "1883" is a string, not a number.
        if (node->Tag() == "!") {
            add_error(node->Mark(), key_path,
                      std::format("expected {}, got quoted string \"{}\"", expected, text));
            return std::nullopt;
        }
        std::int64_t value{};
        const auto* const end = text.data() + text.size();
        const auto [ptr, ec] = std::from_chars(text.data(), end, value);
        if (ec != std::errc{} || ptr != end) {
            add_error(node->Mark(), key_path, std::format("expected {}, got '{}'", expected, text));
            return std::nullopt;
        }
        if (value < min || value > max) {
            add_error(node->Mark(), key_path,
                      std::format("invalid value {}; expected {}", value, expected));
            return std::nullopt;
        }
        return value;
    }

    // Unquoted YAML boolean: true/True/TRUE or false/False/FALSE (the YAML 1.2 core schema).
    // YAML 1.1 words such as yes/no/on/off and quoted strings are rejected, so nothing is
    // interpreted silently.
    std::optional<bool> read_bool(const YAML::Node& map, std::string_view key,
                                  std::string_view path, bool required = true)
    {
        const auto node = field(map, key, path, required);
        if (!node) {
            return std::nullopt;
        }
        const auto key_path = child_path(path, key);
        if (!node->IsScalar()) {
            add_error(node->Mark(), key_path,
                      std::format("expected true or false, got {}", kind_of(*node)));
            return std::nullopt;
        }
        const std::string& text = node->Scalar();
        if (node->Tag() == "!") {
            add_error(node->Mark(), key_path,
                      std::format("expected true or false, got quoted string \"{}\"", text));
            return std::nullopt;
        }
        if (text == "true" || text == "True" || text == "TRUE") {
            return true;
        }
        if (text == "false" || text == "False" || text == "FALSE") {
            return false;
        }
        add_error(node->Mark(), key_path, std::format("expected true or false, got '{}'", text));
        return std::nullopt;
    }

    template <typename Key>
    void check_unique(std::map<Key, FirstSeen>& seen, Key key, const std::string& path,
                      const YAML::Mark& mark, std::string_view problem)
    {
        const auto [it, inserted] = seen.try_emplace(std::move(key), FirstSeen{path, mark});
        if (inserted) {
            return;
        }
        const FirstSeen& first = it->second;
        const auto line =
            first.mark.is_null() ? std::string{} : std::format(", line {}", first.mark.line + 1);
        add_error(mark, path, std::format("{} (first at {}{})", problem, first.path, line));
    }

    // Like read_integer, but also returns the value's position for later cross-field errors.
    std::optional<Marked<std::int64_t>>
    read_marked_integer(const YAML::Node& map, std::string_view key, std::string_view path,
                        std::int64_t min, std::int64_t max, std::string_view expected,
                        bool required = true)
    {
        const auto value = read_integer(map, key, path, min, max, expected, required);
        if (!value) {
            return std::nullopt;
        }
        return Marked<std::int64_t>{.value = *value, .mark = map[std::string{key}].Mark()};
    }

    template <typename Enum, std::size_t N>
    std::optional<Marked<Enum>>
    read_enum(const YAML::Node& map, std::string_view key, std::string_view path,
              const std::array<EnumName<Enum>, N>& names, bool required = true)
    {
        const auto text = read_string(map, key, path, required);
        if (!text) {
            return std::nullopt;
        }
        const auto* const it = std::ranges::find(names, text->value, &EnumName<Enum>::name);
        if (it == names.end()) {
            add_error(text->mark, child_path(path, key),
                      std::format("invalid value '{}'; expected one of: {}", text->value,
                                  names_of(names)));
            return std::nullopt;
        }
        return Marked<Enum>{.value = it->value, .mark = text->mark};
    }

    // Finite, non-zero number (integer or decimal notation; quoted strings are rejected).
    std::optional<Marked<double>> read_scale(const YAML::Node& map, std::string_view key,
                                             std::string_view path)
    {
        const auto node = field(map, key, path, false);
        if (!node) {
            return std::nullopt;
        }
        const auto key_path = child_path(path, key);
        constexpr std::string_view expected = "a finite, non-zero number";
        if (!node->IsScalar() || node->Tag() == "!") {
            add_error(node->Mark(), key_path,
                      std::format("expected {}, got {}", expected,
                                  node->IsScalar() ? "a quoted string" : kind_of(*node)));
            return std::nullopt;
        }
        const std::string& text = node->Scalar();
        double value{};
        const auto* const end = text.data() + text.size();
        const auto [ptr, ec] = std::from_chars(text.data(), end, value);
        if (ec != std::errc{} || ptr != end || !std::isfinite(value) || value == 0.0) {
            add_error(node->Mark(), key_path, std::format("expected {}, got '{}'", expected, text));
            return std::nullopt;
        }
        return Marked<double>{.value = value, .mark = node->Mark()};
    }

    void check_host(const ScalarField& host, const std::string& path)
    {
        if (host.value.empty()) {
            add_error(host.mark, path, "must not be empty");
        } else if (contains_whitespace(host.value)) {
            add_error(host.mark, path, std::format("'{}' must not contain whitespace", host.value));
        }
    }

    void check_asset(const ScalarField& asset, const std::string& path)
    {
        if (!is_valid_asset(asset.value)) {
            add_error(asset.mark, path,
                      std::format("'{}' is invalid; expected at least 3 dot-separated lowercase "
                                  "segments matching [a-z0-9_-]+ (e.g. site01.line01.press01)",
                                  asset.value));
        }
    }

    // Validates the tag and enforces global (asset, tag) uniqueness across every source.
    void check_tag(const ScalarField& tag, const std::string& path,
                   const std::optional<ScalarField>& asset)
    {
        if (!is_valid_tag(tag.value)) {
            add_error(tag.mark, path,
                      std::format("'{}' is invalid; expected a lowercase identifier "
                                  "matching [a-z0-9_-]+",
                                  tag.value));
        }
        if (asset) {
            check_unique(tag_first_seen_, std::pair{asset->value, tag.value}, path, tag.mark,
                         std::format("duplicate tag '{}' for asset '{}'", tag.value, asset->value));
        }
    }

    GatewayConfig parse_root(const YAML::Node& root)
    {
        GatewayConfig config;
        if (root.IsNull()) {
            add_error(root.Mark(), "",
                      "configuration is empty; expected a mapping with key mqtt and at least one "
                      "acquisition source (opcua with assets, and/or modbus, and/or fins, and/or "
                      "slmp)");
            return config;
        }
        if (!expect_map(root, "")) {
            return config;
        }
        check_keys(root, "",
                   {"opcua", "mqtt", "runtime", "persistence", "assets", "modbus", "fins", "slmp"});

        const auto opcua = field(root, "opcua", "", false);
        if (opcua) {
            config.opcua = parse_opcua(*opcua);
        }
        if (const auto mqtt = field(root, "mqtt", "", true)) {
            config.mqtt = parse_mqtt(*mqtt);
        }
        if (const auto runtime = field(root, "runtime", "", false)) {
            config.runtime = parse_runtime(*runtime);
        }
        if (const auto persistence = field(root, "persistence", "", false)) {
            config.persistence = parse_persistence(*persistence);
        }
        const auto assets = field(root, "assets", "", false);
        if (assets) {
            config.assets = parse_assets(*assets);
        }
        const auto modbus = field(root, "modbus", "", false);
        if (modbus) {
            config.modbus = parse_modbus(*modbus);
        }
        const auto fins = field(root, "fins", "", false);
        if (fins) {
            config.fins = parse_fins(*fins);
        }
        const auto slmp = field(root, "slmp", "", false);
        if (slmp) {
            config.slmp = parse_slmp(*slmp);
        }
        check_sources(root, opcua.has_value(), assets.has_value(),
                      modbus.has_value() || fins.has_value() || slmp.has_value());
        return config;
    }

    // OPC UA is configured by opcua + assets together; at least one source must exist.
    // `polled` is true when a modbus, fins or slmp section is present.
    void check_sources(const YAML::Node& root, bool opcua, bool assets, bool polled)
    {
        if (opcua && !assets) {
            add_error(root.Mark(), "",
                      "missing required key 'assets' (required when 'opcua' is configured)");
        } else if (assets && !opcua) {
            add_error(root.Mark(), "",
                      "missing required key 'opcua' (required when 'assets' is configured)");
        } else if (!opcua && !polled) {
            add_error(root.Mark(), "",
                      "no acquisition source configured; expected 'opcua' with 'assets' "
                      "(OPC UA) and/or 'modbus' (Modbus TCP) and/or 'fins' (Omron FINS/UDP) "
                      "and/or 'slmp' (Mitsubishi SLMP)");
        }
    }

    OpcUaConfig parse_opcua(const YAML::Node& node)
    {
        constexpr std::string_view path = "opcua";
        OpcUaConfig opcua;
        if (!expect_map(node, path)) {
            return opcua;
        }
        check_keys(node, path, {"endpoint", "subscription_interval_ms"});

        if (const auto endpoint = read_string(node, "endpoint", path)) {
            if (!is_valid_endpoint(endpoint->value)) {
                add_error(
                    endpoint->mark, "opcua.endpoint",
                    std::format("'{}' is invalid; expected opc.tcp://<host>[:<port>][/<path>]",
                                endpoint->value));
            }
            opcua.endpoint = endpoint->value;
        }
        if (const auto interval = read_integer(node, "subscription_interval_ms", path, 1, 3'600'000,
                                               "an integer between 1 and 3600000")) {
            opcua.subscription_interval = std::chrono::milliseconds{*interval};
        }
        return opcua;
    }

    MqttConfig parse_mqtt(const YAML::Node& node)
    {
        constexpr std::string_view path = "mqtt";
        MqttConfig mqtt;
        if (!expect_map(node, path)) {
            return mqtt;
        }
        check_keys(node, path, {"host", "port", "qos", "topic_prefix", "client_id"});

        if (const auto host = read_string(node, "host", path)) {
            check_host(*host, "mqtt.host");
            mqtt.host = host->value;
        }
        if (const auto port =
                read_integer(node, "port", path, 1, 65'535, "an integer between 1 and 65535")) {
            mqtt.port = static_cast<std::uint16_t>(*port);
        }
        if (const auto qos = read_integer(node, "qos", path, 0, 2, "0, 1 or 2")) {
            mqtt.qos = static_cast<MqttQos>(*qos);
        }
        if (const auto prefix = read_string(node, "topic_prefix", path)) {
            if (const auto problem = topic_prefix_problem(prefix->value)) {
                add_error(prefix->mark, "mqtt.topic_prefix",
                          std::format("'{}' is invalid: {}", prefix->value, *problem));
            }
            mqtt.topic_prefix = prefix->value;
        }
        if (const auto client_id = read_string(node, "client_id", path, false)) {
            if (client_id->value.empty()) {
                add_error(client_id->mark, "mqtt.client_id", "must not be empty when present");
            } else if (contains_whitespace(client_id->value)) {
                add_error(client_id->mark, "mqtt.client_id",
                          std::format("'{}' must not contain whitespace", client_id->value));
            }
            mqtt.client_id = client_id->value;
        }
        return mqtt;
    }

    RuntimeConfig parse_runtime(const YAML::Node& node)
    {
        constexpr std::string_view path = "runtime";
        RuntimeConfig runtime;
        if (!expect_map(node, path)) {
            return runtime;
        }
        check_keys(node, path, {"queue_capacity", "shutdown_drain_timeout_ms"});

        if (const auto capacity = read_integer(node, "queue_capacity", path, 1, 1'000'000,
                                               "an integer between 1 and 1000000", false)) {
            runtime.queue_capacity = static_cast<std::size_t>(*capacity);
        }
        if (const auto drain = read_integer(node, "shutdown_drain_timeout_ms", path, 100, 60'000,
                                            "an integer between 100 and 60000", false)) {
            runtime.shutdown_drain_timeout = std::chrono::milliseconds{*drain};
        }
        return runtime;
    }

    // Every key is validated even when enabled is false, so typos are caught; path is required
    // only when enabled. No filesystem access: the runtime opens the store.
    PersistenceConfig parse_persistence(const YAML::Node& node)
    {
        constexpr std::string_view path = "persistence";
        PersistenceConfig persistence;
        if (!expect_map(node, path)) {
            return persistence;
        }
        check_keys(node, path,
                   {"enabled", "path", "max_messages", "max_bytes", "overflow", "sync"});

        if (const auto enabled = read_bool(node, "enabled", path, false)) {
            persistence.enabled = *enabled;
        }
        if (persistence.enabled && !node["path"].IsDefined()) {
            add_error(node.Mark(), path,
                      "missing required key 'path' (required when 'enabled' is true)");
        }
        if (const auto file = read_string(node, "path", path, false)) {
            if (file->value.empty()) {
                add_error(file->mark, "persistence.path", "must not be empty");
            } else if (file->value.find('\0') != std::string::npos) {
                add_error(file->mark, "persistence.path", "must not contain NUL characters");
            }
            persistence.path = file->value;
        }
        if (const auto messages = read_integer(
                node, "max_messages", path, 1, kMaxStoreMessages,
                std::format("an integer between 1 and {}", kMaxStoreMessages), false)) {
            persistence.max_messages = static_cast<std::size_t>(*messages);
        }
        if (const auto bytes =
                read_integer(node, "max_bytes", path, kMinStoreBytes, kMaxStoreBytes,
                             std::format("an integer between {} and {} (1 KiB to 1 TiB)",
                                         kMinStoreBytes, kMaxStoreBytes),
                             false)) {
            persistence.max_bytes = static_cast<std::uint64_t>(*bytes);
        }
        if (const auto overflow = read_enum(node, "overflow", path, kStoreOverflows, false)) {
            persistence.overflow = overflow->value;
        }
        if (const auto sync = read_enum(node, "sync", path, kStoreSyncModes, false)) {
            persistence.sync = sync->value;
        }
        return persistence;
    }

    std::vector<AssetConfig> parse_assets(const YAML::Node& node)
    {
        std::vector<AssetConfig> assets;
        if (!expect_non_empty_sequence(node, "assets", "asset")) {
            return assets;
        }
        std::size_t index = 0;
        for (const auto& asset_node : node) {
            assets.push_back(parse_asset(asset_node, std::format("assets[{}]", index++)));
        }
        return assets;
    }

    AssetConfig parse_asset(const YAML::Node& node, const std::string& path)
    {
        AssetConfig asset;
        if (!expect_map(node, path)) {
            return asset;
        }
        check_keys(node, path, {"asset", "nodes"});

        const auto id = read_string(node, "asset", path);
        if (id) {
            const auto id_path = child_path(path, "asset");
            check_asset(*id, id_path);
            check_unique(
                asset_first_seen_, id->value, id_path, id->mark,
                std::format("asset '{}' is declared in more than one asset block", id->value));
            asset.asset = id->value;
        }

        if (const auto nodes = field(node, "nodes", path, true)) {
            const auto nodes_path = child_path(path, "nodes");
            if (expect_non_empty_sequence(*nodes, nodes_path, "node")) {
                std::size_t index = 0;
                for (const auto& node_entry : *nodes) {
                    asset.nodes.push_back(
                        parse_node(node_entry, std::format("{}[{}]", nodes_path, index++), id));
                }
            }
        }
        return asset;
    }

    NodeConfig parse_node(const YAML::Node& node, const std::string& path,
                          const std::optional<ScalarField>& asset)
    {
        NodeConfig result;
        if (!expect_map(node, path)) {
            return result;
        }
        check_keys(node, path, {"node_id", "tag", "unit"});

        if (const auto node_id = read_string(node, "node_id", path)) {
            const auto node_id_path = child_path(path, "node_id");
            if (!is_valid_node_id(node_id->value)) {
                add_error(node_id->mark, node_id_path,
                          std::format("'{}' is invalid; expected an OPC UA NodeId such as "
                                      "ns=2;s=Line01.Press01.Pressure",
                                      node_id->value));
            }
            check_unique(node_id_first_seen_, node_id->value, node_id_path, node_id->mark,
                         std::format("duplicate node_id '{}'", node_id->value));
            result.node_id = node_id->value;
        }

        if (const auto tag = read_string(node, "tag", path)) {
            check_tag(*tag, child_path(path, "tag"), asset);
            result.tag = tag->value;
        }

        if (const auto unit = read_string(node, "unit", path, false)) {
            result.unit = unit->value;
        }
        return result;
    }

    // ---- Modbus TCP ---------------------------------------------------------------------------

    ModbusConfig parse_modbus(const YAML::Node& node)
    {
        constexpr std::string_view path = "modbus";
        ModbusConfig modbus;
        if (!expect_map(node, path)) {
            return modbus;
        }
        check_keys(node, path, {"devices"});
        if (const auto devices = field(node, "devices", path, true)) {
            if (expect_non_empty_sequence(*devices, "modbus.devices", "device")) {
                std::size_t index = 0;
                for (const auto& device : *devices) {
                    modbus.devices.push_back(
                        parse_modbus_device(device, std::format("modbus.devices[{}]", index++)));
                }
            }
        }
        return modbus;
    }

    void parse_source_id(const YAML::Node& node, const std::string& path, std::string& out)
    {
        const auto id = read_string(node, "source_id", path);
        if (!id) {
            return;
        }
        const auto id_path = child_path(path, "source_id");
        if (!is_valid_source_id(id->value)) {
            add_error(id->mark, id_path,
                      std::format("'{}' is invalid; expected 1 to 64 characters matching "
                                  "[a-z0-9][a-z0-9_-]*",
                                  id->value));
        } else if (id->value == kOpcUaSourceId) {
            add_error(id->mark, id_path,
                      std::format("'{}' is reserved for the OPC UA source", id->value));
        }
        check_unique(source_first_seen_, id->value, id_path, id->mark,
                     std::format("duplicate source_id '{}'", id->value));
        out = id->value;
    }

    ModbusDeviceConfig parse_modbus_device(const YAML::Node& node, const std::string& path)
    {
        ModbusDeviceConfig device;
        if (!expect_map(node, path)) {
            return device;
        }
        check_keys(
            node, path,
            {"source_id", "host", "port", "unit_id", "poll_interval_ms", "timeout_ms", "points"});
        parse_source_id(node, path, device.source_id);
        if (const auto host = read_string(node, "host", path)) {
            check_host(*host, child_path(path, "host"));
            device.host = host->value;
        }
        if (const auto port = read_integer(node, "port", path, 1, 65'535,
                                           "an integer between 1 and 65535", false)) {
            device.port = static_cast<std::uint16_t>(*port);
        }
        if (const auto unit_id =
                read_integer(node, "unit_id", path, 1, 255, "an integer between 1 and 255")) {
            device.unit_id = static_cast<std::uint8_t>(*unit_id);
        }
        parse_poll_timing(node, path, device.poll_interval, device.timeout);
        if (const auto points = field(node, "points", path, true)) {
            const auto points_path = child_path(path, "points");
            if (expect_non_empty_sequence(*points, points_path, "point")) {
                std::size_t index = 0;
                for (const auto& point : *points) {
                    device.points.push_back(
                        parse_modbus_point(point, std::format("{}[{}]", points_path, index++)));
                }
            }
        }
        return device;
    }

    // poll_interval_ms and timeout_ms of a polled device (Modbus TCP, FINS/UDP): same ranges and
    // the same rule for both protocols. `poll_interval` and `timeout` hold the defaults on entry.
    void parse_poll_timing(const YAML::Node& node, const std::string& path,
                           std::chrono::milliseconds& poll_interval,
                           std::chrono::milliseconds& timeout)
    {
        if (const auto poll = read_integer(node, "poll_interval_ms", path, 100, 3'600'000,
                                           "an integer between 100 and 3600000", false)) {
            poll_interval = std::chrono::milliseconds{*poll};
        }
        const auto explicit_timeout = read_marked_integer(node, "timeout_ms", path, 10, 60'000,
                                                          "an integer between 10 and 60000", false);
        if (!explicit_timeout) {
            // Only an explicit timeout can conflict with the poll interval.
            timeout = std::min(timeout, poll_interval);
            return;
        }
        timeout = std::chrono::milliseconds{explicit_timeout->value};
        if (timeout > poll_interval) {
            add_error(explicit_timeout->mark, child_path(path, "timeout_ms"),
                      std::format("{} ms must not exceed poll_interval_ms ({} ms)", timeout.count(),
                                  poll_interval.count()));
        }
    }

    ModbusPointConfig parse_modbus_point(const YAML::Node& node, const std::string& path)
    {
        ModbusPointConfig point;
        if (!expect_map(node, path)) {
            return point;
        }
        check_keys(node, path,
                   {"asset", "tag", "unit", "table", "offset", "type", "word_order", "scale"});
        const auto asset = read_string(node, "asset", path);
        if (asset) {
            check_asset(*asset, child_path(path, "asset"));
            point.asset = asset->value;
        }
        if (const auto tag = read_string(node, "tag", path)) {
            check_tag(*tag, child_path(path, "tag"), asset);
            point.tag = tag->value;
        }
        if (const auto unit = read_string(node, "unit", path, false)) {
            point.unit = unit->value;
        }
        const auto table = read_enum(node, "table", path, kModbusTables);
        const auto offset = read_marked_integer(node, "offset", path, 0, 65'535,
                                                "a zero-based address between 0 and 65535");
        const auto type = read_enum(node, "type", path, kModbusTypes);
        const auto word_order = read_enum(node, "word_order", path, kModbusWordOrders, false);
        const auto scale = read_scale(node, "scale", path);

        point.table = table ? table->value : point.table;
        point.offset = offset ? static_cast<std::uint16_t>(offset->value) : point.offset;
        point.type = type ? type->value : point.type;
        point.word_order =
            word_order ? std::optional{word_order->value} : std::optional<ModbusWordOrder>{};
        point.scale = scale ? std::optional{scale->value} : std::optional<double>{};
        if (type) {
            check_type_options(node, path, *type, word_order, scale);
            if (table) {
                check_type_in_table(path, *table, *type);
            }
            if (offset) {
                check_register_range(path, *offset, type->value);
            }
        }
        return point;
    }

    void check_type_in_table(const std::string& path, const Marked<ModbusTable>& table,
                             const Marked<ModbusDataType>& type)
    {
        const bool bool_type = type.value == ModbusDataType::Bool;
        if (is_bit_table(table.value) && !bool_type) {
            add_error(type.mark, child_path(path, "type"),
                      std::format("'{}' is not valid for table '{}'; coils and discrete_inputs "
                                  "only support bool",
                                  name_of(kModbusTypes, type.value),
                                  name_of(kModbusTables, table.value)));
        } else if (!is_bit_table(table.value) && bool_type) {
            add_error(type.mark, child_path(path, "type"),
                      std::format("'bool' is not valid for table '{}'; use coils or "
                                  "discrete_inputs (bits inside registers are not supported)",
                                  name_of(kModbusTables, table.value)));
        }
    }

    void check_register_range(const std::string& path, const Marked<std::int64_t>& offset,
                              ModbusDataType type)
    {
        constexpr std::int64_t kLastAddress = 65'535;
        const auto last = offset.value + modbus_width(type) - 1;
        if (last > kLastAddress) {
            add_error(offset.mark, child_path(path, "offset"),
                      std::format("'{}' at offset {} needs addresses {}..{}, beyond the last "
                                  "address {}",
                                  name_of(kModbusTypes, type), offset.value, offset.value, last,
                                  kLastAddress));
        }
    }

    void check_type_options(const YAML::Node& node, const std::string& path,
                            const Marked<ModbusDataType>& type,
                            const std::optional<Marked<ModbusWordOrder>>& word_order,
                            const std::optional<Marked<double>>& scale)
    {
        const auto type_name = name_of(kModbusTypes, type.value);
        const bool wide = modbus_width(type.value) == 2;
        if (wide && !word_order && !node["word_order"].IsDefined()) {
            add_error(node.Mark(), path,
                      std::format("missing required key 'word_order' for 32-bit type '{}'; "
                                  "expected one of: {}",
                                  type_name, names_of(kModbusWordOrders)));
        } else if (!wide && word_order) {
            add_error(word_order->mark, child_path(path, "word_order"),
                      std::format("is only valid for 32-bit types (uint32, int32, float32), not "
                                  "'{}'",
                                  type_name));
        }
        if (type.value == ModbusDataType::Bool && scale) {
            add_error(scale->mark, child_path(path, "scale"), "is not valid for type 'bool'");
        }
    }

    // ---- Omron FINS/UDP -------------------------------------------------------------------------

    FinsConfig parse_fins(const YAML::Node& node)
    {
        constexpr std::string_view path = "fins";
        FinsConfig fins;
        if (!expect_map(node, path)) {
            return fins;
        }
        check_keys(node, path, {"devices"});
        if (const auto devices = field(node, "devices", path, true)) {
            if (expect_non_empty_sequence(*devices, "fins.devices", "device")) {
                std::size_t index = 0;
                for (const auto& device : *devices) {
                    fins.devices.push_back(
                        parse_fins_device(device, std::format("fins.devices[{}]", index++)));
                }
            }
        }
        return fins;
    }

    FinsDeviceConfig parse_fins_device(const YAML::Node& node, const std::string& path)
    {
        FinsDeviceConfig device;
        if (!expect_map(node, path)) {
            return device;
        }
        check_keys(node, path,
                   {"source_id", "host", "port", "local_port", "plc", "gateway", "poll_interval_ms",
                    "timeout_ms", "max_words_per_read", "dm_area_words", "max_gap_words", "retry",
                    "points"});
        parse_source_id(node, path, device.source_id);
        if (const auto host = read_string(node, "host", path)) {
            check_host(*host, child_path(path, "host"));
            device.host = host->value;
        }
        if (const auto port = read_integer(node, "port", path, 1, 65'535,
                                           "an integer between 1 and 65535", false)) {
            device.port = static_cast<std::uint16_t>(*port);
        }
        parse_fins_local_port(node, path, device);
        const auto plc = parse_fins_node(node, "plc", path);
        const auto gateway = parse_fins_node(node, "gateway", path);
        device.plc = plc ? plc->value : device.plc;
        device.gateway = gateway ? gateway->value : device.gateway;
        if (plc && gateway && plc->value.network == gateway->value.network &&
            plc->value.node == gateway->value.node) {
            add_error(gateway->mark, child_path(path, "gateway"),
                      std::format("must be a different FINS node than plc (both network {}, "
                                  "node {})",
                                  plc->value.network, plc->value.node));
        }
        parse_poll_timing(node, path, device.poll_interval, device.timeout);
        parse_fins_limits(node, path, device);
        if (const auto retry = field(node, "retry", path, false)) {
            parse_fins_retry(*retry, child_path(path, "retry"), device);
        }
        if (const auto points = field(node, "points", path, true)) {
            const auto points_path = child_path(path, "points");
            if (expect_non_empty_sequence(*points, points_path, "point")) {
                std::size_t index = 0;
                for (const auto& point : *points) {
                    device.points.push_back(parse_fins_point(
                        point, std::format("{}[{}]", points_path, index++), device));
                }
            }
        }
        return device;
    }

    // 0 = ephemeral. A fixed port can be bound by one socket only, so it is unique per gateway.
    void parse_fins_local_port(const YAML::Node& node, const std::string& path,
                               FinsDeviceConfig& device)
    {
        const auto local = read_marked_integer(node, "local_port", path, 0, 65'535,
                                               "an integer between 0 (ephemeral) and 65535", false);
        if (!local) {
            return;
        }
        device.local_port = static_cast<std::uint16_t>(local->value);
        if (local->value != 0) {
            check_unique(
                fins_local_port_first_seen_, local->value, child_path(path, "local_port"),
                local->mark,
                std::format("local_port {} is used by more than one FINS device", local->value));
        }
    }

    // "plc" / "gateway": { network: 0..127 (default 0), node: 1..254, unit: 0..255 (default 0) }.
    std::optional<Marked<FinsNodeAddress>>
    parse_fins_node(const YAML::Node& parent, std::string_view key, const std::string& path)
    {
        const auto node = field(parent, key, path, true);
        if (!node) {
            return std::nullopt;
        }
        const auto node_path = child_path(path, key);
        if (!expect_map(*node, node_path)) {
            return std::nullopt;
        }
        check_keys(*node, node_path, {"network", "node", "unit"});
        FinsNodeAddress address;
        const auto network = read_integer(*node, "network", node_path, 0, 127,
                                          "an integer between 0 (local network) and 127", false);
        const auto number =
            read_integer(*node, "node", node_path, 1, 254, "an integer between 1 and 254");
        const auto unit =
            read_integer(*node, "unit", node_path, 0, 255, "an integer between 0 and 255", false);
        address.network = network ? static_cast<std::uint8_t>(*network) : address.network;
        address.unit = unit ? static_cast<std::uint8_t>(*unit) : address.unit;
        if (!number) {
            return std::nullopt;
        }
        address.node = static_cast<std::uint8_t>(*number);
        return Marked<FinsNodeAddress>{.value = address, .mark = node->Mark()};
    }

    void parse_fins_limits(const YAML::Node& node, const std::string& path,
                           FinsDeviceConfig& device)
    {
        if (const auto words = read_integer(
                node, "max_words_per_read", path, 1, kMaxFinsWordsPerRead,
                std::format("an integer between 1 and {}", kMaxFinsWordsPerRead), false)) {
            device.max_words_per_read = static_cast<std::uint16_t>(*words);
        }
        if (const auto area = read_integer(
                node, "dm_area_words", path, 1, kMaxFinsDmAreaWords,
                std::format("an integer between 1 and {} (number of DM words, D0..D(n-1))",
                            kMaxFinsDmAreaWords),
                false)) {
            device.dm_area_words = static_cast<std::uint32_t>(*area);
        }
        if (const auto gap = read_integer(
                node, "max_gap_words", path, 0, kMaxFinsWordsPerRead - 1,
                std::format("an integer between 0 and {}", kMaxFinsWordsPerRead - 1), false)) {
            device.max_gap_words = static_cast<std::uint16_t>(*gap);
        }
    }

    // retry: { max_attempts: 1..5, retry_delay_ms: 0..5000, retryable_end_codes: ["0x1234"] }
    void parse_fins_retry(const YAML::Node& node, const std::string& path, FinsDeviceConfig& device)
    {
        if (!expect_map(node, path)) {
            return;
        }
        check_keys(node, path, {"max_attempts", "retry_delay_ms", "retryable_end_codes"});
        if (const auto attempts = read_integer(node, "max_attempts", path, 1, 5,
                                               "an integer between 1 and 5", false)) {
            device.max_attempts = static_cast<std::uint8_t>(*attempts);
        }
        if (const auto delay = read_integer(node, "retry_delay_ms", path, 0, 5'000,
                                            "an integer between 0 and 5000", false)) {
            device.retry_delay = std::chrono::milliseconds{*delay};
        }
        parse_retryable_end_codes(node, path, "FINS", device.retryable_end_codes);
    }

    // retryable_end_codes: optional sequence of distinct nonzero end codes ("0x1234"), shared by
    // FINS and SLMP.
    void parse_retryable_end_codes(const YAML::Node& node, const std::string& path,
                                   std::string_view protocol, std::vector<std::uint16_t>& out)
    {
        const auto codes = field(node, "retryable_end_codes", path, false);
        if (!codes) {
            return;
        }
        const auto codes_path = child_path(path, "retryable_end_codes");
        if (!codes->IsSequence()) {
            add_error(codes->Mark(), codes_path,
                      std::format("expected a sequence, got {}", kind_of(*codes)));
            return;
        }
        std::set<std::uint16_t> seen;
        std::size_t index = 0;
        for (const auto& entry : *codes) {
            const auto entry_path = std::format("{}[{}]", codes_path, index++);
            const auto code = parse_end_code(entry, entry_path, protocol);
            if (!code) {
                continue;
            }
            if (!seen.insert(*code).second) {
                add_error(entry.Mark(), entry_path,
                          std::format("duplicate end code 0x{:04X}", *code));
                continue;
            }
            out.push_back(*code);
        }
    }

    // A nonzero 16-bit end code written as 0x followed by exactly four hex digits.
    std::optional<std::uint16_t> parse_end_code(const YAML::Node& node, const std::string& path,
                                                std::string_view protocol)
    {
        const std::string expected = std::format(
            "a nonzero {} end code written as 0x and four hex digits, e.g. \"0x0201\"", protocol);
        if (!node.IsScalar()) {
            add_error(node.Mark(), path,
                      std::format("expected {}, got {}", expected, kind_of(node)));
            return std::nullopt;
        }
        const std::string& text = node.Scalar();
        unsigned value = 0;
        bool valid = text.size() == 6 && (text.starts_with("0x") || text.starts_with("0X"));
        if (valid) {
            const auto* const end = text.data() + text.size();
            const auto [ptr, ec] = std::from_chars(text.data() + 2, end, value, 16);
            valid = ec == std::errc{} && ptr == end && value != 0;
        }
        if (!valid) {
            add_error(node.Mark(), path, std::format("expected {}, got '{}'", expected, text));
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(value);
    }

    FinsPointConfig parse_fins_point(const YAML::Node& node, const std::string& path,
                                     const FinsDeviceConfig& device)
    {
        FinsPointConfig point;
        if (!expect_map(node, path)) {
            return point;
        }
        check_keys(node, path,
                   {"asset", "tag", "unit", "dm_address", "type", "word_order", "bit", "scale"});
        const auto asset = read_string(node, "asset", path);
        if (asset) {
            check_asset(*asset, child_path(path, "asset"));
            point.asset = asset->value;
        }
        if (const auto tag = read_string(node, "tag", path)) {
            check_tag(*tag, child_path(path, "tag"), asset);
            point.tag = tag->value;
        }
        if (const auto unit = read_string(node, "unit", path, false)) {
            point.unit = unit->value;
        }
        const auto address =
            read_marked_integer(node, "dm_address", path, 0, 65'535,
                                "a decimal DM word number between 0 and 65535 (D29001 is 29001)");
        const auto type = read_enum(node, "type", path, kFinsTypes);
        const auto word_order = read_enum(node, "word_order", path, kFinsWordOrders, false);
        const auto bit =
            read_marked_integer(node, "bit", path, 0, 15, "a bit number between 0 and 15", false);
        const auto scale = read_scale(node, "scale", path);

        point.dm_address = address ? static_cast<std::uint16_t>(address->value) : point.dm_address;
        point.type = type ? type->value : point.type;
        point.word_order =
            word_order ? std::optional{word_order->value} : std::optional<FinsWordOrder>{};
        point.bit = bit ? std::optional{static_cast<std::uint8_t>(bit->value)}
                        : std::optional<std::uint8_t>{};
        point.scale = scale ? std::optional{scale->value} : std::optional<double>{};
        if (type) {
            check_fins_type_options(node, path, *type, word_order, bit, scale);
            if (address) {
                check_dm_range(path, *address, type->value, device);
            }
        }
        return point;
    }

    void check_fins_type_options(const YAML::Node& node, const std::string& path,
                                 const Marked<FinsDataType>& type,
                                 const std::optional<Marked<FinsWordOrder>>& word_order,
                                 const std::optional<Marked<std::int64_t>>& bit,
                                 const std::optional<Marked<double>>& scale)
    {
        check_word_bit_scale(node, path, name_of(kFinsTypes, type.value),
                             fins_width(type.value) == 2, type.value == FinsDataType::Bool,
                             word_order ? std::optional{word_order->mark}
                                        : std::optional<YAML::Mark>{},
                             names_of(kFinsWordOrders), bit, scale);
    }

    // The option rules shared by FINS DM and SLMP D points: word_order exactly for 32-bit types,
    // bit exactly for bool, no scale for bool.
    void check_word_bit_scale(const YAML::Node& node, const std::string& path,
                              std::string_view type_name, bool wide, bool is_bool,
                              const std::optional<YAML::Mark>& word_order,
                              const std::string& word_order_names,
                              const std::optional<Marked<std::int64_t>>& bit,
                              const std::optional<Marked<double>>& scale)
    {
        if (wide && !word_order && !node["word_order"].IsDefined()) {
            add_error(node.Mark(), path,
                      std::format("missing required key 'word_order' for 32-bit type '{}'; "
                                  "expected one of: {}",
                                  type_name, word_order_names));
        } else if (!wide && word_order) {
            add_error(*word_order, child_path(path, "word_order"),
                      std::format("is only valid for 32-bit types (uint32, int32, float32), not "
                                  "'{}'",
                                  type_name));
        }
        if (is_bool && !bit && !node["bit"].IsDefined()) {
            add_error(node.Mark(), path,
                      "missing required key 'bit' for type 'bool'; expected a bit number "
                      "between 0 and 15");
        } else if (!is_bool && bit) {
            add_error(bit->mark, child_path(path, "bit"),
                      std::format("is only valid for type 'bool', not '{}'", type_name));
        }
        if (is_bool && scale) {
            add_error(scale->mark, child_path(path, "scale"), "is not valid for type 'bool'");
        }
    }

    // Every word of the point must lie in the device's DM area and fit one read.
    void check_dm_range(const std::string& path, const Marked<std::int64_t>& address,
                        FinsDataType type, const FinsDeviceConfig& device)
    {
        const auto width = static_cast<std::int64_t>(fins_width(type));
        const auto last = address.value + width - 1;
        const auto area = static_cast<std::int64_t>(device.dm_area_words);
        if (last >= area) {
            add_error(address.mark, child_path(path, "dm_address"),
                      std::format("'{}' at dm_address {} needs D{}..D{}, beyond the DM area "
                                  "D0..D{} (dm_area_words {})",
                                  name_of(kFinsTypes, type), address.value, address.value, last,
                                  area - 1, area));
        } else if (width > device.max_words_per_read) {
            add_error(address.mark, child_path(path, "dm_address"),
                      std::format("'{}' needs {} words in one read, but max_words_per_read is {}",
                                  name_of(kFinsTypes, type), width, device.max_words_per_read));
        }
    }

    // ---- Mitsubishi SLMP (3E binary, TCP) -------------------------------------------------------

    SlmpConfig parse_slmp(const YAML::Node& node)
    {
        constexpr std::string_view path = "slmp";
        SlmpConfig slmp;
        if (!expect_map(node, path)) {
            return slmp;
        }
        check_keys(node, path, {"devices"});
        if (const auto devices = field(node, "devices", path, true)) {
            if (expect_non_empty_sequence(*devices, "slmp.devices", "device")) {
                std::size_t index = 0;
                for (const auto& device : *devices) {
                    slmp.devices.push_back(
                        parse_slmp_device(device, std::format("slmp.devices[{}]", index++)));
                }
            }
        }
        return slmp;
    }

    SlmpDeviceConfig parse_slmp_device(const YAML::Node& node, const std::string& path)
    {
        SlmpDeviceConfig device;
        if (!expect_map(node, path)) {
            return device;
        }
        check_keys(node, path,
                   {"source_id", "host", "port", "route", "monitoring_timer_ms", "poll_interval_ms",
                    "timeout_ms", "connect_timeout_ms", "max_words_per_read", "d_area_words",
                    "max_gap_words", "retry", "points"});
        parse_source_id(node, path, device.source_id);
        if (const auto host = read_string(node, "host", path)) {
            check_host(*host, child_path(path, "host"));
            device.host = host->value;
        }
        // Required: SLMP has no standard port.
        if (const auto port = read_integer(node, "port", path, 1, 65'535,
                                           "an integer between 1 and 65535 (the PLC's configured "
                                           "SLMP/MC protocol TCP port)")) {
            device.port = static_cast<std::uint16_t>(*port);
        }
        if (const auto route = field(node, "route", path, false)) {
            device.route = parse_slmp_route(*route, child_path(path, "route"));
        }
        if (const auto timer = read_marked_integer(
                node, "monitoring_timer_ms", path, kSlmpTimerUnitMs, kMaxSlmpMonitoringTimerMs,
                std::format("an integer between {} and {}", kSlmpTimerUnitMs,
                            kMaxSlmpMonitoringTimerMs),
                false)) {
            if (timer->value % kSlmpTimerUnitMs != 0) {
                add_error(timer->mark, child_path(path, "monitoring_timer_ms"),
                          std::format("{} is not a multiple of {} ms (the SLMP monitoring timer "
                                      "unit)",
                                      timer->value, kSlmpTimerUnitMs));
            } else {
                device.monitoring_timer = std::chrono::milliseconds{timer->value};
            }
        }
        parse_poll_timing(node, path, device.poll_interval, device.timeout);
        if (const auto connect = read_integer(node, "connect_timeout_ms", path, 10, 60'000,
                                              "an integer between 10 and 60000", false)) {
            device.connect_timeout = std::chrono::milliseconds{*connect};
        }
        parse_slmp_limits(node, path, device);
        if (const auto retry = field(node, "retry", path, false)) {
            parse_slmp_retry(*retry, child_path(path, "retry"), device);
        }
        if (const auto points = field(node, "points", path, true)) {
            const auto points_path = child_path(path, "points");
            if (expect_non_empty_sequence(*points, points_path, "point")) {
                std::size_t index = 0;
                for (const auto& point : *points) {
                    device.points.push_back(parse_slmp_point(
                        point, std::format("{}[{}]", points_path, index++), device));
                }
            }
        }
        return device;
    }

    // route: { network, station, module_io, multidrop }, each optional, decimal or 0x-prefixed
    // hex. Byte/word ranges only: the PLC validates the routing and answers with an end code.
    SlmpRouteConfig parse_slmp_route(const YAML::Node& node, const std::string& path)
    {
        SlmpRouteConfig route;
        if (!expect_map(node, path)) {
            return route;
        }
        check_keys(node, path, {"network", "station", "module_io", "multidrop"});
        constexpr std::string_view byte = "an integer between 0 and 255 (decimal, or hex such "
                                          "as 0xFF)";
        if (const auto network = read_integer_or_hex(node, "network", path, 0xFF, byte)) {
            route.network = static_cast<std::uint8_t>(*network);
        }
        if (const auto station = read_integer_or_hex(node, "station", path, 0xFF, byte)) {
            route.station = static_cast<std::uint8_t>(*station);
        }
        if (const auto module_io = read_integer_or_hex(
                node, "module_io", path, 0xFFFF,
                "an integer between 0 and 65535 (decimal, or hex such as 0x03FF)")) {
            route.module_io = static_cast<std::uint16_t>(*module_io);
        }
        if (const auto multidrop = read_integer_or_hex(node, "multidrop", path, 0xFF, byte)) {
            route.multidrop = static_cast<std::uint8_t>(*multidrop);
        }
        return route;
    }

    // An optional unquoted integer in 0..max, decimal or 0x-prefixed hexadecimal.
    std::optional<std::int64_t> read_integer_or_hex(const YAML::Node& map, std::string_view key,
                                                    std::string_view path, std::int64_t max,
                                                    std::string_view expected)
    {
        const auto node = field(map, key, path, false);
        if (!node) {
            return std::nullopt;
        }
        const auto key_path = child_path(path, key);
        if (!node->IsScalar() || node->Tag() == "!") {
            add_error(node->Mark(), key_path,
                      std::format("expected {}, got {}", expected,
                                  node->IsScalar() ? "a quoted string" : kind_of(*node)));
            return std::nullopt;
        }
        const std::string& text = node->Scalar();
        const bool hex = text.starts_with("0x") || text.starts_with("0X");
        const char* const begin = text.data() + (hex ? 2 : 0);
        const char* const end = text.data() + text.size();
        std::uint64_t value{};
        const auto [ptr, ec] = std::from_chars(begin, end, value, hex ? 16 : 10);
        if (begin == end || ec != std::errc{} || ptr != end) {
            add_error(node->Mark(), key_path, std::format("expected {}, got '{}'", expected, text));
            return std::nullopt;
        }
        if (value > static_cast<std::uint64_t>(max)) {
            add_error(node->Mark(), key_path,
                      std::format("invalid value {}; expected {}", text, expected));
            return std::nullopt;
        }
        return static_cast<std::int64_t>(value);
    }

    void parse_slmp_limits(const YAML::Node& node, const std::string& path,
                           SlmpDeviceConfig& device)
    {
        if (const auto words = read_integer(
                node, "max_words_per_read", path, 1, kMaxSlmpWordsPerRead,
                std::format("an integer between 1 and {}", kMaxSlmpWordsPerRead), false)) {
            device.max_words_per_read = static_cast<std::uint16_t>(*words);
        }
        if (const auto area = read_integer(
                node, "d_area_words", path, 1, kMaxSlmpDAreaWords,
                std::format("an integer between 1 and {} (number of D registers, D0..D(n-1))",
                            kMaxSlmpDAreaWords),
                false)) {
            device.d_area_words = static_cast<std::uint32_t>(*area);
        }
        if (const auto gap = read_integer(
                node, "max_gap_words", path, 0, kMaxSlmpWordsPerRead - 1,
                std::format("an integer between 0 and {}", kMaxSlmpWordsPerRead - 1), false)) {
            device.max_gap_words = static_cast<std::uint16_t>(*gap);
        }
    }

    // retry: { max_attempts: 1..5, retry_delay_ms: 0..5000, retryable_end_codes: ["0xC059"] }
    void parse_slmp_retry(const YAML::Node& node, const std::string& path, SlmpDeviceConfig& device)
    {
        if (!expect_map(node, path)) {
            return;
        }
        check_keys(node, path, {"max_attempts", "retry_delay_ms", "retryable_end_codes"});
        if (const auto attempts = read_integer(node, "max_attempts", path, 1, 5,
                                               "an integer between 1 and 5", false)) {
            device.max_attempts = static_cast<std::uint8_t>(*attempts);
        }
        if (const auto delay = read_integer(node, "retry_delay_ms", path, 0, 5'000,
                                            "an integer between 0 and 5000", false)) {
            device.retry_delay = std::chrono::milliseconds{*delay};
        }
        parse_retryable_end_codes(node, path, "SLMP", device.retryable_end_codes);
    }

    SlmpPointConfig parse_slmp_point(const YAML::Node& node, const std::string& path,
                                     const SlmpDeviceConfig& device)
    {
        SlmpPointConfig point;
        if (!expect_map(node, path)) {
            return point;
        }
        check_keys(node, path,
                   {"asset", "tag", "unit", "d_address", "type", "word_order", "bit", "scale"});
        const auto asset = read_string(node, "asset", path);
        if (asset) {
            check_asset(*asset, child_path(path, "asset"));
            point.asset = asset->value;
        }
        if (const auto tag = read_string(node, "tag", path)) {
            check_tag(*tag, child_path(path, "tag"), asset);
            point.tag = tag->value;
        }
        if (const auto unit = read_string(node, "unit", path, false)) {
            point.unit = unit->value;
        }
        const auto address = read_marked_integer(
            node, "d_address", path, 0, kMaxSlmpDAreaWords - 1,
            std::format("a decimal D register number between 0 and {} (D100 is 100)",
                        kMaxSlmpDAreaWords - 1));
        const auto type = read_enum(node, "type", path, kSlmpTypes);
        const auto word_order = read_enum(node, "word_order", path, kSlmpWordOrders, false);
        const auto bit =
            read_marked_integer(node, "bit", path, 0, 15, "a bit number between 0 and 15", false);
        const auto scale = read_scale(node, "scale", path);

        point.d_address = address ? static_cast<std::uint32_t>(address->value) : point.d_address;
        point.type = type ? type->value : point.type;
        point.word_order =
            word_order ? std::optional{word_order->value} : std::optional<SlmpWordOrder>{};
        point.bit = bit ? std::optional{static_cast<std::uint8_t>(bit->value)}
                        : std::optional<std::uint8_t>{};
        point.scale = scale ? std::optional{scale->value} : std::optional<double>{};
        if (type) {
            check_word_bit_scale(node, path, name_of(kSlmpTypes, type->value),
                                 slmp_width(type->value) == 2, type->value == SlmpDataType::Bool,
                                 word_order ? std::optional{word_order->mark}
                                            : std::optional<YAML::Mark>{},
                                 names_of(kSlmpWordOrders), bit, scale);
            if (address) {
                check_d_range(path, *address, type->value, device);
            }
        }
        return point;
    }

    // Every word of the point must lie in the device's D range and fit one read.
    void check_d_range(const std::string& path, const Marked<std::int64_t>& address,
                       SlmpDataType type, const SlmpDeviceConfig& device)
    {
        const auto width = static_cast<std::int64_t>(slmp_width(type));
        const auto last = address.value + width - 1;
        const auto area = static_cast<std::int64_t>(device.d_area_words);
        if (last >= area) {
            add_error(address.mark, child_path(path, "d_address"),
                      std::format("'{}' at d_address {} needs D{}..D{}, beyond the D range "
                                  "D0..D{} (d_area_words {})",
                                  name_of(kSlmpTypes, type), address.value, address.value, last,
                                  area - 1, area));
        } else if (width > device.max_words_per_read) {
            add_error(address.mark, child_path(path, "d_address"),
                      std::format("'{}' needs {} words in one read, but max_words_per_read is {}",
                                  name_of(kSlmpTypes, type), width, device.max_words_per_read));
        }
    }

    std::string source_name_;
    std::vector<std::string> errors_;
    std::map<std::string, FirstSeen> asset_first_seen_;
    std::map<std::string, FirstSeen> node_id_first_seen_;
    std::map<std::pair<std::string, std::string>, FirstSeen> tag_first_seen_;
    std::map<std::string, FirstSeen> source_first_seen_;
    std::map<std::int64_t, FirstSeen> fins_local_port_first_seen_;
};

} // namespace

ConfigError::ConfigError(std::vector<std::string> errors)
    : std::runtime_error{join(errors, "\n")},
      errors_{std::make_shared<const std::vector<std::string>>(std::move(errors))}
{}

GatewayConfig load_config_file(const std::filesystem::path& path)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        throw ConfigError({std::format(
            "{}: configuration file does not exist or is not a regular file", path.string())});
    }
    const std::ifstream file{path, std::ios::binary};
    if (!file) {
        throw ConfigError(
            {std::format("{}: cannot read configuration file; check permissions", path.string())});
    }
    std::ostringstream contents;
    contents << file.rdbuf();
    return parse_config(contents.str(), path.string());
}

GatewayConfig parse_config(std::string_view yaml, std::string_view source_name)
{
    return Parser{source_name}.parse(yaml);
}

} // namespace ieg::config
