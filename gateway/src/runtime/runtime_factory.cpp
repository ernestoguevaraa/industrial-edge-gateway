#include "ieg/acquisition/opcua_source.hpp"
#include "ieg/modbus/modbus_tcp_source.hpp"
#include "ieg/mqtt/mqtt_publisher.hpp"
#include "ieg/opcua/open62541_client.hpp"
#include "ieg/persistence/message_store.hpp"
#include "ieg/runtime/gateway_runtime.hpp"
#include "runtime/fins_source_factory.hpp"
#include "runtime/slmp_source_factory.hpp"
#include "runtime/telemetry_mapping.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace ieg::runtime {
namespace {

using SourceList = std::vector<std::unique_ptr<acquisition::IAcquisitionSource>>;

// One source per configured source; constructing them performs no network activity (clients
// connect on their own worker threads after start()).
SourceList make_sources(const config::GatewayConfig& config)
{
    SourceList sources;
    if (config.opcua) {
        // The OPC UA client is owned by its acquisition source; the runtime only sees the
        // SDK-neutral IAcquisitionSource.
        sources.push_back(std::make_unique<acquisition::OpcUaSource>(
            std::string{detail::kOpcUaSourceId},
            std::make_unique<opcua::Open62541Client>(opcua::Open62541ClientOptions{
                .endpoint = config.opcua->endpoint,
                .publishing_interval = config.opcua->subscription_interval})));
    }
    for (const auto& device : config.modbus.devices) {
        // LibModbusClient is created, used and destroyed on the source's own worker thread.
        sources.push_back(std::make_unique<modbus::ModbusTcpSource>(device));
    }
    for (const auto& device : config.fins.devices) {
        // FinsUdpClient is created, used and destroyed on the source's own worker thread; no
        // datagram is sent before start().
        sources.push_back(detail::make_fins_source(device));
    }
    for (const auto& device : config.slmp.devices) {
        // SlmpTcpClient is created, used and destroyed on the source's own worker thread; it does
        // not connect before start().
        sources.push_back(detail::make_slmp_source(device));
    }
    return sources;
}

persistence::MessageStoreOptions store_options_from(const config::PersistenceConfig& persistence)
{
    return persistence::MessageStoreOptions{
        .path = persistence.path,
        .max_messages = persistence.max_messages,
        .max_bytes = persistence.max_bytes,
        .overflow = persistence.overflow == config::StoreOverflow::RejectNew
                        ? persistence::OverflowPolicy::RejectNew
                        : persistence::OverflowPolicy::DropOldest,
        .sync = persistence.sync == config::StoreSync::Normal ? persistence::SyncMode::Normal
                                                              : persistence::SyncMode::Full};
}

std::string absolute_path(const std::filesystem::path& path)
{
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    return (error ? path : absolute).string();
}

[[noreturn]] void throw_store_startup_error(const std::string& problem,
                                            const std::filesystem::path& path,
                                            const persistence::StoreError& error)
{
    throw StartupError(problem + ": '" + absolute_path(path) + "' (" +
                       std::string{persistence::to_string(error.kind())} + "): " + error.what());
}

// Opens the message store. A corrupt or foreign file (or one of a newer schema version) is moved
// aside and replaced by an empty store, so live data keeps flowing; any other failure (cannot
// open, locked by another instance, I/O) is a StartupError.
std::unique_ptr<persistence::IMessageStore>
open_message_store(const config::PersistenceConfig& config)
{
    using persistence::StoreErrorKind;
    const auto options = store_options_from(config);
    try {
        return std::make_unique<persistence::SqliteMessageStore>(options);
    } catch (const persistence::StoreError& error) {
        if (error.kind() != StoreErrorKind::Corrupt &&
            error.kind() != StoreErrorKind::Incompatible) {
            throw_store_startup_error("cannot open the message store", options.path, error);
        }
        std::filesystem::path moved_to;
        try {
            moved_to =
                persistence::quarantine_store_file(options.path, std::chrono::system_clock::now());
        } catch (const std::filesystem::filesystem_error& rename_error) {
            throw_store_startup_error("the message store is unusable and cannot be moved aside (" +
                                          std::string{rename_error.what()} + ")",
                                      options.path, error);
        }
        spdlog::error("event=store_quarantined path={} moved_to={} kind={} error=\"{}\" "
                      "action=\"starting with an empty store; the quarantined file is kept\"",
                      absolute_path(options.path), absolute_path(moved_to),
                      persistence::to_string(error.kind()), error.what());
    }
    try {
        return std::make_unique<persistence::SqliteMessageStore>(options);
    } catch (const persistence::StoreError& error) {
        throw_store_startup_error("cannot open a new message store after moving the unusable one "
                                  "aside",
                                  options.path, error);
    }
}

void log_store_opened(const config::PersistenceConfig& config,
                      const persistence::IMessageStore& store)
{
    const auto stats = store.stats();
    spdlog::info("event=store_opened path={} backlog_messages={} backlog_bytes={} "
                 "max_messages={} max_bytes={} overflow={} sync={} evicted_at_open={}",
                 absolute_path(config.path), stats.messages, stats.bytes, stats.max_messages,
                 stats.max_bytes,
                 config.overflow == config::StoreOverflow::RejectNew ? "reject_new" : "drop_oldest",
                 config.sync == config::StoreSync::Normal ? "normal" : "full", stats.evicted);
}

} // namespace

void validate_runtime_config(const config::GatewayConfig& config)
{
    std::string errors;
    if (config.mqtt.qos != config::MqttQos::AtLeastOnce) {
        errors += "\n - mqtt.qos must be 1 (at least once); got " +
                  std::to_string(static_cast<int>(config.mqtt.qos));
    }
    if (!errors.empty()) {
        throw StartupError("configuration is not supported by this runtime:" + errors);
    }
}

RuntimeOptions runtime_options_from(const config::GatewayConfig& config)
{
    return RuntimeOptions{.queue_capacity = config.runtime.queue_capacity,
                          .drain_timeout = config.runtime.shutdown_drain_timeout,
                          .report_interval = RuntimeOptions{}.report_interval,
                          .store_forward = StoreForwardOptions{}};
}

std::unique_ptr<GatewayRuntime> make_gateway_runtime(const config::GatewayConfig& config)
{
    validate_runtime_config(config);
    if (config.mqtt.client_id.empty()) {
        spdlog::warn("event=mqtt_client_id_fallback message=\"mqtt.client_id is not configured; "
                     "using the development fallback ieg-gateway-<hostname>, which is not stable "
                     "across container recreation\"");
    }
    try {
        auto publisher = std::make_unique<mqtt::MqttPublisher>(
            mqtt::MqttPublisherOptions{.host = config.mqtt.host,
                                       .port = config.mqtt.port,
                                       .topic_prefix = config.mqtt.topic_prefix,
                                       .client_id = config.mqtt.client_id});
        // Absent or disabled persistence: no store, no file, the MVP 2 behavior.
        std::unique_ptr<persistence::IMessageStore> store;
        if (config.persistence.enabled) {
            store = open_message_store(config.persistence);
            log_store_opened(config.persistence, *store);
        }
        return std::make_unique<GatewayRuntime>(config, make_sources(config), std::move(publisher),
                                                std::move(store), runtime_options_from(config));
    } catch (const std::invalid_argument& error) {
        throw StartupError(std::string{"invalid gateway configuration: "} + error.what());
    }
}

} // namespace ieg::runtime
