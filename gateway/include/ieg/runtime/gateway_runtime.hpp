#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/config/gateway_config.hpp"
#include "ieg/core/bounded_queue.hpp"
#include "ieg/output/telemetry_publisher.hpp"
#include "ieg/persistence/message_store.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// Gateway runtime: wires the acquisition sources (producers: the OPC UA source and one source per
// Modbus TCP, Omron FINS/UDP and Mitsubishi SLMP device), the bounded telemetry queue and a
// telemetry publisher (single consumer thread) together, with bounded shutdown. With a message
// store it adds store-and-forward (see docs/MVP3_STORE_AND_FORWARD_DESIGN.md). The runtime depends
// only on the SDK-neutral IAcquisitionSource, ITelemetryPublisher and IMessageStore interfaces.
namespace ieg::runtime {

// Store-and-forward tuning, used only when the runtime has a message store. Not configurable
// from YAML.
struct StoreForwardOptions
{
    // Most points written to the store in one transaction.
    std::size_t spill_batch{500};
    // Longest time a point taken from the queue waits in memory before it is written.
    std::chrono::milliseconds spill_interval{1000};
    // Stored messages published per acknowledge transaction (a crash before the acknowledge
    // republishes at most this many).
    std::size_t replay_batch{100};
    // Delay before the next attempt after a retryable publish failure: min(initial * 2^n, max).
    // A new MQTT connection resets it.
    std::chrono::milliseconds retry_initial_delay{500};
    std::chrono::milliseconds retry_max_delay{30'000};
    // Delay before the store is tried again after a store error: min(initial * 2^n, max).
    std::chrono::milliseconds store_retry_initial_delay{1000};
    std::chrono::milliseconds store_retry_max_delay{60'000};
    // A stored message is dropped once this many attempts that reached the broker (or may have:
    // Timeout, retryable rejection, publish threw) have failed. 0 = no cap.
    std::int64_t max_attempts{10};
    // This many consecutive permanent broker rejections pause the replay instead of dropping
    // more messages. 0 = never pause.
    std::size_t permanent_pause_threshold{10};
};

struct RuntimeOptions
{
    // In telemetry points. How long it bridges an MQTT outage depends on the telemetry rate.
    std::size_t queue_capacity{10'000};
    // Bound for publishing the points still queued at shutdown.
    std::chrono::milliseconds drain_timeout{3000};
    // Period of the telemetry summary log.
    std::chrono::milliseconds report_interval{10'000};
    // Only used with a message store.
    StoreForwardOptions store_forward{};
};

// Counters since start. `queue` is a snapshot of the telemetry queue.
struct RuntimeStats
{
    std::uint64_t received{};       // acquisition updates
    std::uint64_t enqueued{};       // points accepted by the queue
    std::uint64_t queue_dropped{};  // oldest points evicted because the queue was full
    std::uint64_t no_value{};       // updates without a value (no TelemetryPoint created)
    std::uint64_t unknown_item{};   // updates for an item a known source was never asked for
    std::uint64_t unknown_source{}; // updates from a source_id the runtime does not know
    std::uint64_t delivered{};
    std::uint64_t not_connected{};
    std::uint64_t unavailable{};
    std::uint64_t timeout{};
    std::uint64_t rejected{};
    std::uint64_t invalid_point{};
    std::uint64_t publish_errors{};    // publish() threw (unexpected)
    std::uint64_t stopped_in_flight{}; // the point whose publish() returned Stopped at shutdown
    std::uint64_t shutdown_dropped{};  // points neither delivered nor stored at shutdown
    core::QueueStats queue{};
    // Store-and-forward (always 0 without a message store). The failure counters above count
    // attempts; delivered includes replayed.
    std::uint64_t stored{};            // messages written to the store
    std::uint64_t replayed{};          // stored messages delivered
    std::uint64_t store_evicted{};     // stored messages deleted by drop_oldest (also at open)
    std::uint64_t store_rejected{};    // messages the store refused (reject_new, too large)
    std::uint64_t store_errors{};      // failed store operations
    std::uint64_t permanent_dropped{}; // messages dropped after a permanent failure or max_attempts
    // Live points dropped after a retryable publish failure while the store was unavailable
    // (MemoryOnly: one attempt per point, as without a store).
    std::uint64_t memory_only_dropped{};
    std::size_t backlog_messages{}; // messages in the store now
    std::uint64_t backlog_bytes{};  // their topic + payload bytes
};

// Per configured item, keyed by (source_id, locator): updates without a value and what the most
// recent one reported. last_no_value_status is the raw protocol status (OPC UA StatusCode, e.g.
// 0x80340000 BadNodeIdUnknown, or a Modbus exception code) and is absent when the source reported
// none; last_no_value_diagnostic is the source's symbolic reason (e.g. "timeout"), empty if none.
struct ItemDiagnostics
{
    std::string asset;
    std::string tag;
    std::string source_id;
    std::string protocol;
    // Adapter-native locator (the OPC UA NodeId, or "<asset>/<tag>" for a Modbus, FINS or SLMP
    // point).
    std::string locator;
    std::uint64_t no_value{};
    std::optional<acquisition::NativeStatusCode> last_no_value_status;
    std::string last_no_value_diagnostic;
};

// Startup validation failure (configuration not usable by this runtime).
class StartupError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class GatewayRuntime
{
public:
    // Builds the item table and the queue; no threads and no network activity.
    // `sources` must contain exactly one source per configured source ID (the OPC UA source
    // "opcua-main" if configured, and each Modbus device's source_id), in any order. Each
    // source is asked for its configured items; updates are accepted only for a known
    // (source_id, item_id). Throws std::invalid_argument for unusable input (no points, missing,
    // unexpected or duplicate sources, no publisher, zero capacity).
    GatewayRuntime(const config::GatewayConfig& config,
                   std::vector<std::unique_ptr<acquisition::IAcquisitionSource>> sources,
                   std::unique_ptr<output::ITelemetryPublisher> publisher, RuntimeOptions options);
    // As above, with store-and-forward through `store` (the runtime takes ownership; null means
    // no store, exactly like the constructor above). Only the consumer thread uses the store; it
    // is closed by stop().
    GatewayRuntime(const config::GatewayConfig& config,
                   std::vector<std::unique_ptr<acquisition::IAcquisitionSource>> sources,
                   std::unique_ptr<output::ITelemetryPublisher> publisher,
                   std::unique_ptr<persistence::IMessageStore> store, RuntimeOptions options);
    // Convenience for a configuration with exactly one source.
    GatewayRuntime(const config::GatewayConfig& config,
                   std::unique_ptr<acquisition::IAcquisitionSource> source,
                   std::unique_ptr<output::ITelemetryPublisher> publisher, RuntimeOptions options);
    // Calls stop().
    ~GatewayRuntime();

    GatewayRuntime(const GatewayRuntime&) = delete;
    GatewayRuntime& operator=(const GatewayRuntime&) = delete;
    GatewayRuntime(GatewayRuntime&&) = delete;
    GatewayRuntime& operator=(GatewayRuntime&&) = delete;

    // Starts the monitor thread, the publisher, the consumer thread and finally the acquisition
    // sources (producers last), one after another. If any start fails, every source whose
    // start() was attempted is stopped (stop() is safe after a failed start()), then the queue
    // is closed and drained and the publisher stopped, and the exception is rethrown. Call at
    // most once.
    void start();

    // Bounded shutdown: stop all sources (producers, concurrently) -> close the queue -> drain the
    // consumer until it is done or drain_timeout passes (then the publisher is stopped to
    // interrupt a blocked publish) -> stop the publisher -> join. With a message store, points
    // that were not delivered are written to the store instead (which may take one store
    // transaction beyond drain_timeout), and the store is closed. Idempotent; must not be called
    // from an adapter callback.
    void stop() noexcept;

    [[nodiscard]] RuntimeStats stats() const;
    [[nodiscard]] std::vector<ItemDiagnostics> item_diagnostics() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// Rejects configurations this runtime cannot honour (MQTT QoS other than 1). Throws StartupError
// listing every problem.
void validate_runtime_config(const config::GatewayConfig& config);

[[nodiscard]] RuntimeOptions runtime_options_from(const config::GatewayConfig& config);

// Production wiring: validate_runtime_config(), then an OpcUaSource wrapping an Open62541Client
// (if OPC UA is configured), one ModbusTcpSource per Modbus device, an MqttPublisher and, if
// persistence is enabled, the SqliteMessageStore, all built from the configuration without
// network activity (opening the store reads and may write its file). A corrupt or foreign store
// file is moved aside and replaced by an empty store. Throws StartupError for invalid
// configuration, adapter options or a store that cannot be opened.
[[nodiscard]] std::unique_ptr<GatewayRuntime>
make_gateway_runtime(const config::GatewayConfig& config);

} // namespace ieg::runtime
