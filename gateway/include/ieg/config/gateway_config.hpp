#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ieg::config {

enum class MqttQos : std::uint8_t
{
    AtMostOnce = 0,
    AtLeastOnce = 1,
    ExactlyOnce = 2
};

struct OpcUaConfig
{
    std::string endpoint;
    std::chrono::milliseconds subscription_interval{};

    friend bool operator==(const OpcUaConfig&, const OpcUaConfig&) = default;
};

struct MqttConfig
{
    std::string host;
    std::uint16_t port{};
    MqttQos qos{MqttQos::AtLeastOnce};
    std::string topic_prefix;
    // Optional. Empty means the publisher's development fallback ("ieg-gateway-<hostname>"),
    // which is not a stable identity; configure one for production.
    std::string client_id;
};

// Optional "runtime" section; members keep these defaults when it is absent.
struct RuntimeConfig
{
    // Capacity of the in-memory telemetry queue, in telemetry points. How long it can bridge an
    // MQTT outage depends on the telemetry rate.
    std::size_t queue_capacity{10'000};
    // Upper bound for publishing the points still queued when the gateway shuts down.
    std::chrono::milliseconds shutdown_drain_timeout{3000};
};

// ---- Persistence (store-and-forward, MVP 3) ----------------------------------------------------

// What the message store does when a new message would exceed max_messages or max_bytes.
enum class StoreOverflow : std::uint8_t
{
    // Delete the oldest stored messages until the new one fits (keep the most recent data).
    DropOldest,
    // Keep the stored messages and refuse the new one.
    RejectNew
};

// SQLite `synchronous` level of the message store (the journal is always WAL).
enum class StoreSync : std::uint8_t
{
    // Every committed write is flushed to stable storage: survives a power loss.
    Full,
    // Survives a process crash; the most recent writes may be lost on a power loss. Fewer fsyncs.
    Normal
};

// Optional "persistence" section; members keep these defaults when it is absent. Disabled by
// default: no store file is created and the gateway behaves as without store-and-forward. The
// defaults equal those of persistence::MessageStoreOptions.
struct PersistenceConfig
{
    bool enabled{false};
    // Message store file (SQLite). Required when enabled; kept verbatim, so a relative path is
    // relative to the gateway's working directory. The parent directory must exist.
    std::string path;
    std::size_t max_messages{100'000};
    // Topic + payload bytes of the stored messages (not the size of the file on disk).
    std::uint64_t max_bytes{std::uint64_t{64} * 1024 * 1024};
    StoreOverflow overflow{StoreOverflow::DropOldest};
    StoreSync sync{StoreSync::Full};

    friend bool operator==(const PersistenceConfig&, const PersistenceConfig&) = default;
};

struct NodeConfig
{
    std::string node_id;
    std::string tag;
    std::string unit;
};

struct AssetConfig
{
    // Dot-separated hierarchy with at least three segments, e.g. "site01.line01.press01".
    std::string asset;
    std::vector<NodeConfig> nodes;
};

// ---- Modbus TCP --------------------------------------------------------------------------------
//
// Data convention (fixed; see docs/MVP2_MODBUS_DESIGN.md):
//  - `offset` is the ZERO-BASED PDU address within its table (holding register 40001 is
//    table holding_registers, offset 0). A 32-bit value occupies registers offset and offset+1.
//  - Within one 16-bit register the byte order is always big-endian (high byte first), as the
//    Modbus Application Protocol specifies; it is not configurable.
//  - 32-bit types need an explicit word order: high_word_first means register `offset` holds
//    bits 31..16 ("ABCD"); low_word_first means it holds bits 15..0 ("CDAB"). Byte-swapped
//    layouts ("BADC", "DCBA") are not supported.
//  - int16/int32 are two's complement; float32 is IEEE 754 binary32.
//  - Coils and discrete inputs are bool only; registers are never bool.
//  - Without `scale`, integer types yield integers and float32 yields a double. With `scale`,
//    the value is raw * scale as a double.

enum class ModbusTable : std::uint8_t
{
    Coils,
    DiscreteInputs,
    HoldingRegisters,
    InputRegisters
};

enum class ModbusDataType : std::uint8_t
{
    Bool,
    UInt16,
    Int16,
    UInt32,
    Int32,
    Float32
};

enum class ModbusWordOrder : std::uint8_t
{
    HighWordFirst,
    LowWordFirst
};

// Number of 16-bit registers (or bits, for Bool) a value of `type` occupies.
[[nodiscard]] constexpr std::uint32_t modbus_width(ModbusDataType type) noexcept
{
    switch (type) {
    case ModbusDataType::UInt32:
    case ModbusDataType::Int32:
    case ModbusDataType::Float32:
        return 2;
    case ModbusDataType::Bool:
    case ModbusDataType::UInt16:
    case ModbusDataType::Int16:
        return 1;
    }
    return 1;
}

[[nodiscard]] constexpr bool is_bit_table(ModbusTable table) noexcept
{
    return table == ModbusTable::Coils || table == ModbusTable::DiscreteInputs;
}

struct ModbusPointConfig
{
    std::string asset;
    std::string tag;
    std::string unit;
    ModbusTable table{ModbusTable::HoldingRegisters};
    std::uint16_t offset{};
    ModbusDataType type{ModbusDataType::UInt16};
    // Present exactly for 32-bit types.
    std::optional<ModbusWordOrder> word_order;
    // Finite and non-zero when present; never present for Bool.
    std::optional<double> scale;

    friend bool operator==(const ModbusPointConfig&, const ModbusPointConfig&) = default;
};

struct ModbusDeviceConfig
{
    // Unique acquisition source ID, e.g. "press-plc"; kOpcUaSourceId is reserved.
    std::string source_id;
    std::string host;
    std::uint16_t port{502};
    // 1..255 (0 is the broadcast address, which never answers a read).
    std::uint8_t unit_id{};
    std::chrono::milliseconds poll_interval{1000};
    // Per request; never longer than poll_interval. Defaults to min(1000 ms, poll_interval).
    std::chrono::milliseconds timeout{1000};
    std::vector<ModbusPointConfig> points;
};

// Optional "modbus" section.
struct ModbusConfig
{
    std::vector<ModbusDeviceConfig> devices;
};

// ---- Omron FINS/UDP (MVP 4) ---------------------------------------------------------------------
//
// Read-only DM word reads (Memory Area Read 01 01, area 0x82); see docs/MVP4_FINS_DESIGN.md.
// Data convention, identical to Modbus registers:
//  - `dm_address` is the DM word number in DECIMAL: D29001 is dm_address 29001. A 32-bit value
//    occupies dm_address and dm_address+1.
//  - Bytes inside each DM word are big-endian on the wire (fixed by FINS).
//  - 32-bit types need an explicit word order: high_word_first means D<dm_address> holds bits
//    31..16; low_word_first means it holds bits 15..0. Never defaulted: take it from the PLC
//    program's register map.
//  - bool is one bit (0 = least significant .. 15) of the word D<dm_address>.
//  - Without `scale`, integer types yield integers and float32 yields a double. With `scale`,
//    the value is raw * scale as a double.

enum class FinsDataType : std::uint8_t
{
    Bool,
    UInt16,
    Int16,
    UInt32,
    Int32,
    Float32
};

enum class FinsWordOrder : std::uint8_t
{
    HighWordFirst,
    LowWordFirst
};

// Number of DM words a value of `type` occupies.
[[nodiscard]] constexpr std::uint32_t fins_width(FinsDataType type) noexcept
{
    switch (type) {
    case FinsDataType::UInt32:
    case FinsDataType::Int32:
    case FinsDataType::Float32:
        return 2;
    case FinsDataType::Bool:
    case FinsDataType::UInt16:
    case FinsDataType::Int16:
        return 1;
    }
    return 1;
}

struct FinsPointConfig
{
    std::string asset;
    std::string tag;
    std::string unit;
    std::uint16_t dm_address{};
    FinsDataType type{FinsDataType::UInt16};
    // Present exactly for 32-bit types.
    std::optional<FinsWordOrder> word_order;
    // Present exactly for Bool (0..15).
    std::optional<std::uint8_t> bit;
    // Finite and non-zero when present; never present for Bool.
    std::optional<double> scale;

    friend bool operator==(const FinsPointConfig&, const FinsPointConfig&) = default;
};

// One FINS node address (not an IP address).
struct FinsNodeAddress
{
    std::uint8_t network{0}; // 0 = local network, 1..127
    std::uint8_t node{};     // 1..254
    std::uint8_t unit{0};    // 0 = CPU unit

    friend bool operator==(const FinsNodeAddress&, const FinsNodeAddress&) = default;
};

struct FinsDeviceConfig
{
    // Unique acquisition source ID (shared namespace with Modbus devices); kOpcUaSourceId is
    // reserved.
    std::string source_id;
    std::string host;
    std::uint16_t port{9600};
    // 0 = ephemeral; otherwise unique among the FINS devices of one gateway.
    std::uint16_t local_port{0};
    FinsNodeAddress plc;     // destination of requests (DNA/DA1/DA2)
    FinsNodeAddress gateway; // source of requests (SNA/SA1/SA2); must differ from plc
    std::chrono::milliseconds poll_interval{1000};
    // Per request; never longer than poll_interval. Defaults to min(1000 ms, poll_interval).
    std::chrono::milliseconds timeout{1000};
    // CJ2 defaults: 999 words per Memory Area Read, DM D0..D32767. Lower values allowed.
    std::uint16_t max_words_per_read{999};
    std::uint32_t dm_area_words{32'768};
    // Unconfigured words one read block may bridge (0 = never read a word no point covers).
    std::uint16_t max_gap_words{0};
    // Immediate retries within a poll cycle (attempts including the first) and their pause.
    std::uint8_t max_attempts{2};
    std::chrono::milliseconds retry_delay{100};
    // Nonzero FINS end codes an operator verified as transient (exact 16-bit codes). Default:
    // none; every nonzero end code is a failed read either way.
    std::vector<std::uint16_t> retryable_end_codes;
    std::vector<FinsPointConfig> points;
};

// Optional "fins" section.
struct FinsConfig
{
    std::vector<FinsDeviceConfig> devices;
};

// ---- Mitsubishi SLMP, 3E binary over TCP (MVP 5) ------------------------------------------------
//
// Read-only D-register word reads (Device Read 0401, subcommand 0000, device code 0xA8); see
// docs/MVP5_SLMP_DESIGN.md. Data convention, identical to Modbus registers and FINS DM words:
//  - `d_address` is the D register number in DECIMAL: D100 is d_address 100. A 32-bit value
//    occupies d_address and d_address+1.
//  - Bytes inside each D word are little-endian on the wire (fixed by SLMP binary code).
//  - 32-bit types need an explicit word order: high_word_first means D<d_address> holds bits
//    31..16; low_word_first means it holds bits 15..0 (what MELSEC 32-bit instructions such as
//    DMOV store). Never defaulted: take it from the PLC program's register map.
//  - bool is one bit (0 = least significant .. 15) of the word D<d_address>.
//  - Without `scale`, integer types yield integers and float32 yields a double. With `scale`,
//    the value is raw * scale as a double.

enum class SlmpDataType : std::uint8_t
{
    Bool,
    UInt16,
    Int16,
    UInt32,
    Int32,
    Float32
};

enum class SlmpWordOrder : std::uint8_t
{
    HighWordFirst,
    LowWordFirst
};

// Number of D words a value of `type` occupies.
[[nodiscard]] constexpr std::uint32_t slmp_width(SlmpDataType type) noexcept
{
    switch (type) {
    case SlmpDataType::UInt32:
    case SlmpDataType::Int32:
    case SlmpDataType::Float32:
        return 2;
    case SlmpDataType::Bool:
    case SlmpDataType::UInt16:
    case SlmpDataType::Int16:
        return 1;
    }
    return 1;
}

struct SlmpPointConfig
{
    std::string asset;
    std::string tag;
    std::string unit;
    // D register number, 0..16777215 (3-byte SLMP device number).
    std::uint32_t d_address{};
    SlmpDataType type{SlmpDataType::UInt16};
    // Present exactly for 32-bit types.
    std::optional<SlmpWordOrder> word_order;
    // Present exactly for Bool (0..15).
    std::optional<std::uint8_t> bit;
    // Finite and non-zero when present; never present for Bool.
    std::optional<double> scale;

    friend bool operator==(const SlmpPointConfig&, const SlmpPointConfig&) = default;
};

// SLMP request destination. The defaults address the CPU of the station the gateway connects to.
struct SlmpRouteConfig
{
    std::uint8_t network{0x00};
    std::uint8_t station{0xFF};
    std::uint16_t module_io{0x03FF};
    std::uint8_t multidrop{0x00};

    friend bool operator==(const SlmpRouteConfig&, const SlmpRouteConfig&) = default;
};

struct SlmpDeviceConfig
{
    // Unique acquisition source ID (shared namespace with Modbus and FINS devices);
    // kOpcUaSourceId is reserved.
    std::string source_id;
    std::string host;
    // Required: SLMP has no standard port (it is set in the PLC's Ethernet/open settings).
    std::uint16_t port{};
    SlmpRouteConfig route;
    // SLMP monitoring timer sent in every request; a multiple of 250 ms (the wire unit).
    std::chrono::milliseconds monitoring_timer{1000};
    std::chrono::milliseconds poll_interval{1000};
    // Per request; never longer than poll_interval. Defaults to min(1000 ms, poll_interval).
    std::chrono::milliseconds timeout{1000};
    // Deadline of one TCP connect.
    std::chrono::milliseconds connect_timeout{1000};
    // 960 words per Device Read (SLMP bound for word access); D0..D7999 by default (the
    // conservative default; configure the PLC's real D range). Lower limits allowed.
    std::uint16_t max_words_per_read{960};
    std::uint32_t d_area_words{8000};
    // Unconfigured words one read block may bridge (0 = never read a word no point covers).
    std::uint16_t max_gap_words{0};
    // Requests per read that reach the PLC (only listed end codes are repeated) and their pause.
    std::uint8_t max_attempts{2};
    std::chrono::milliseconds retry_delay{100};
    // Nonzero SLMP end codes an operator verified as transient (exact 16-bit codes). Default:
    // none; every nonzero end code is a failed read either way.
    std::vector<std::uint16_t> retryable_end_codes;
    std::vector<SlmpPointConfig> points;
};

// Optional "slmp" section.
struct SlmpConfig
{
    std::vector<SlmpDeviceConfig> devices;
};

// Source ID of the single OPC UA source configured by the "opcua" section.
inline constexpr std::string_view kOpcUaSourceId = "opcua-main";

// A validated configuration has at least one acquisition source: OPC UA (opcua + assets, always
// together) and/or one or more Modbus TCP devices and/or one or more Omron FINS/UDP devices
// and/or one or more Mitsubishi SLMP devices. (asset, tag) is unique across all sources; source
// IDs are unique across Modbus, FINS and SLMP.
struct GatewayConfig
{
    // Absent in Modbus-only deployments.
    std::optional<OpcUaConfig> opcua;
    MqttConfig mqtt;
    RuntimeConfig runtime;
    PersistenceConfig persistence;
    // OPC UA nodes grouped by asset; non-empty exactly when opcua is present.
    std::vector<AssetConfig> assets;
    ModbusConfig modbus;
    FinsConfig fins;
    SlmpConfig slmp;
};

} // namespace ieg::config
