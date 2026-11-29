#pragma once

#include "ieg/core/telemetry_queue.hpp"
#include "ieg/output/telemetry_publisher.hpp"
#include "ieg/persistence/message_store.hpp"
#include "ieg/runtime/gateway_runtime.hpp"
#include "runtime/runtime_counters.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string_view>
#include <vector>

namespace spdlog {
class logger;
} // namespace spdlog

namespace ieg::runtime::detail {

// Publisher connectivity and shutdown, as one consistent snapshot.
struct ConsumerSignals
{
    bool connected{false};
    bool draining{false};
    // Number of Connected transitions so far; a change means a new connection.
    std::uint64_t connections{0};
};

// Mode of the store-and-forward consumer (docs/MVP3_STORE_AND_FORWARD_DESIGN.md §5).
enum class ConsumerMode : std::uint8_t
{
    // Store empty: live points are published as they are taken from the queue; no disk I/O.
    Direct,
    // New points go to the store; while connected the store is replayed oldest first.
    StoreAndForward,
    // StoreAndForward with the replay paused after consecutive permanent rejections.
    Paused,
    // The store failed: MVP 2 behavior (no store) until a store retry succeeds.
    MemoryOnly
};

// "direct", "store_forward", "paused", "memory_only" (the summary log's mode=).
[[nodiscard]] std::string_view to_string(ConsumerMode mode) noexcept;

// What the consumer uses of the runtime. Every reference outlives the consumer; the context is
// built once per consumer and never reassigned.
struct ConsumerContext
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members): never reassigned (above)
    core::TelemetryQueue& queue;
    output::ITelemetryPublisher& publisher;
    persistence::IMessageStore& store;
    const StoreForwardOptions& options;
    RuntimeCounters& counters;
    // Published for the summary log.
    std::atomic<ConsumerMode>& mode;
    spdlog::logger& log;
    // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
    // Current connectivity and shutdown state.
    std::function<ConsumerSignals()> signals;
    // Blocks until the publisher is connected, shutdown begins, or `timeout` passes.
    std::function<void(std::chrono::milliseconds timeout)> wait_for_connection;
};

// The runtime's consumer loop when a message store is configured (store-and-forward). It runs on
// the consumer thread, the only thread that uses the store. Publish and store failures never
// escape it: retryable failures keep the message (in the store), permanent ones drop it, store
// errors switch to MemoryOnly and the store is retried later.
class StoreForwardConsumer
{
public:
    explicit StoreForwardConsumer(ConsumerContext context);

    // Returns once shutdown began (signals().draining) and every point not delivered has been
    // written to the store or counted in shutdown_dropped.
    void run();

private:
    using Clock = std::chrono::steady_clock;

    // A point taken from the queue and encoded, not yet stored or delivered.
    struct PendingMessage
    {
        output::EncodedMessage message;
        persistence::StoreTimestamp created_at;
        // Failed attempts that reached the broker or may have; recorded when stored.
        std::int64_t attempts{0};
    };

    struct Attempt
    {
        output::PublishResult result;
        bool threw{false};
    };

    enum class Verdict : std::uint8_t
    {
        Delivered,
        Retry,
        Drop,
        Pause,
        Stop
    };

    struct Decision
    {
        Verdict verdict{Verdict::Retry};
        // The failed attempt counts towards max_attempts.
        bool counts_as_attempt{false};
    };

    // ---- Modes ----
    void direct_step(const ConsumerSignals& signals);
    void store_forward_step(const ConsumerSignals& signals);
    void memory_only_step(const ConsumerSignals& signals);
    void finish(const ConsumerSignals& signals);

    // ---- Live points ----
    bool take_one(std::chrono::milliseconds timeout);
    void collect(std::chrono::milliseconds timeout);
    void publish_live_head();
    void publish_remaining_live(bool memory_only);
    void persist_remaining();

    // ---- Store ----
    [[nodiscard]] bool spill_due(Clock::time_point now) const;
    bool spill();
    void replay();
    bool acknowledge_and_record(const std::vector<persistence::MessageId>& done,
                                const std::vector<persistence::MessageId>& attempted);
    void refresh_backlog();
    bool try_store_recovery();
    void note_store_write() noexcept;
    template <typename Operation>
    bool store_call(std::string_view operation, Operation&& operation_body);
    void enter_memory_only(std::string_view operation, std::string_view kind, int native_code,
                           std::string_view error);

    // One attempt and what it means for the message.
    struct Outcome
    {
        Attempt attempt;
        Decision decision;
    };

    // ---- Publishing ----
    // attempt(), count() and decide(), in that order.
    Outcome publish_once(std::string_view destination, std::string_view payload);
    Attempt attempt(std::string_view destination, std::string_view payload);
    void count(const Attempt& attempt);
    void count_drop(const Attempt& attempt);
    Decision decide(const Attempt& attempt);
    void note_delivered();
    void log_failure(const Attempt& attempt, std::string_view source, std::string_view action,
                     std::int64_t attempts);
    [[nodiscard]] bool attempts_exhausted(std::int64_t attempts) const noexcept;

    // ---- Transitions ----
    void enter_store_forward(std::string_view reason, const output::PublishResult* cause);
    void exit_store_forward();
    void pause(const output::PublishResult& cause);
    void resume();
    void start_backoff();
    void publish_mode();

    [[nodiscard]] std::chrono::milliseconds wait_budget(Clock::time_point now) const;

    ConsumerContext context_;
    std::deque<PendingMessage> pending_;
    // Stored messages that were delivered (or deliberately dropped) but whose acknowledge failed.
    // The store recovers only once they are acknowledged, so they are never replayed again while
    // the store cannot be written (and a failing acknowledge cannot cause a duplicate storm).
    std::vector<persistence::MessageId> unacknowledged_;

    // When the oldest pending message was taken from the queue.
    Clock::time_point pending_since_;
    // Next attempt after a retryable failure, or after a pause (reset by a new connection unless
    // paused).
    Clock::time_point retry_at_;
    Clock::time_point paused_since_;
    // Next store retry in MemoryOnly.
    Clock::time_point store_retry_at_;
    // Start of the current store-and-forward episode (for store_forward_exit).
    Clock::time_point episode_start_;

    std::size_t backlog_{0};
    std::uint64_t connections_seen_{0};
    // Consecutive permanent broker rejections (pause threshold).
    std::size_t permanent_streak_{0};
    std::uint64_t failed_store_operations_{0};
    // Failures since the last delivery (only the first is logged).
    std::uint64_t failure_streak_{0};
    std::uint64_t episode_replayed_{0};
    unsigned retry_failures_{0};
    // Store errors since the last successful write (store retry backoff). A successful read does
    // not reset it: after "disk full" reads keep working while writes still fail.
    unsigned store_failures_{0};

    ConsumerMode mode_{ConsumerMode::Direct};
    bool paused_{false};
    // A publish returned Stopped: the publisher is stopped (drain deadline); no further attempt.
    bool publisher_stopped_{false};
    bool episode_evictions_logged_{false};
    bool episode_rejections_logged_{false};
};

} // namespace ieg::runtime::detail
