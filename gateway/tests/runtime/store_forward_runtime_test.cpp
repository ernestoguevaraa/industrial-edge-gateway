// GatewayRuntime with a message store (store-and-forward, docs/MVP3_STORE_AND_FORWARD_DESIGN.md):
// a scriptable publisher, a real SqliteMessageStore on a temporary file behind a recording,
// fault-injecting wrapper, and a mock acquisition source played from adapter threads.

#include "acquisition/mock_acquisition_source.hpp"
#include "ieg/domain/telemetry_json.hpp"
#include "ieg/persistence/message_store.hpp"
#include "ieg/runtime/gateway_runtime.hpp"
#include "runtime/log_capture.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace ieg::runtime {
namespace {

using namespace std::chrono_literals;
using LogCapture = ieg::testing::LogCapture;
using output::PublishResult;
using output::PublishStatus;
using output::RetryDisposition;
using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;
using Clock = std::chrono::steady_clock;

[[maybe_unused]] const bool log_capture_installed = LogCapture::install();

constexpr const char* kSourceId = "opcua-main";
constexpr const char* kPressure = "site01.line01.press01/pressure";

config::GatewayConfig test_config()
{
    config::GatewayConfig config;
    config.opcua = config::OpcUaConfig{.endpoint = "opc.tcp://localhost:4840",
                                       .subscription_interval = std::chrono::milliseconds{1000}};
    config.mqtt.host = "localhost";
    config.mqtt.port = 1883;
    config.mqtt.topic_prefix = "industrial";
    config.assets = {
        {.asset = "site01.line01.press01",
         .nodes = {{.node_id = "ns=2;s=Line01.Press01.Pressure", .tag = "pressure", .unit = "bar"},
                   {.node_id = "ns=2;s=Line01.Press01.State", .tag = "state", .unit = ""}}},
    };
    return config;
}

// Short delays so that backoff, spills and store retries happen within milliseconds.
StoreForwardOptions fast_store_forward()
{
    return StoreForwardOptions{.spill_batch = 500,
                               .spill_interval = 50ms,
                               .replay_batch = 100,
                               .retry_initial_delay = 20ms,
                               .retry_max_delay = 100ms,
                               .store_retry_initial_delay = 20ms,
                               .store_retry_max_delay = 100ms,
                               .max_attempts = 10,
                               .permanent_pause_threshold = 10};
}

PublishResult rejected(RetryDisposition retry)
{
    return PublishResult::rejected(retry, "refused by test broker");
}

PublishResult result_of(PublishStatus status)
{
    return PublishResult::of(status, "scripted");
}

template <typename Predicate>
bool eventually(Predicate predicate, std::chrono::milliseconds timeout = 5000ms)
{
    const auto deadline = Clock::now() + timeout;
    while (!predicate()) {
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

// ---- Publisher ----------------------------------------------------------------------------------

struct Attempt
{
    std::string destination;
    std::string payload;
    PublishStatus status{PublishStatus::Delivered};
    std::thread::id thread;
    Clock::time_point at;
};

// Scriptable ITelemetryPublisher. encode() is deterministic: destination "<asset>/<tag>", payload
// the domain JSON. Each publish_encoded() (and publish()) is one recorded attempt that returns the
// next scripted result, else the default (Delivered). A closed gate holds attempts until it
// opens (then the scripted result) or stop() (then Stopped).
class FakePublisher final : public output::ITelemetryPublisher
{
public:
    FakePublisher() = default;
    ~FakePublisher() override { FakePublisher::stop(); }
    FakePublisher(const FakePublisher&) = delete;
    FakePublisher& operator=(const FakePublisher&) = delete;
    FakePublisher(FakePublisher&&) = delete;
    FakePublisher& operator=(FakePublisher&&) = delete;

    void start(output::PublisherStatusCallback on_status) override
    {
        const std::lock_guard lock(mutex_);
        callback_ = std::move(on_status);
    }

    PublishResult publish(const domain::TelemetryPoint& point) override
    {
        ++publish_calls_;
        auto encoded = encode_point(point);
        if (!encoded.ok()) {
            return PublishResult::of(PublishStatus::InvalidPoint, std::move(encoded.error));
        }
        return send(encoded.message.destination, encoded.message.payload);
    }

    [[nodiscard]] output::EncodeResult encode(const domain::TelemetryPoint& point) const override
    {
        ++encode_calls_;
        return encode_point(point);
    }

    PublishResult publish_encoded(std::string_view destination, std::string_view payload) override
    {
        return send(destination, payload);
    }

    void stop() noexcept override
    {
        {
            const std::lock_guard lock(mutex_);
            stopped_ = true;
        }
        changed_.notify_all();
    }

    // Plays the publisher's worker thread reporting a connection state.
    void report(output::PublisherState state)
    {
        output::PublisherStatusCallback callback;
        {
            const std::lock_guard lock(mutex_);
            callback = callback_;
        }
        std::thread([&callback, state] { callback({state, ""}); }).join();
    }

    void script(std::vector<PublishResult> results)
    {
        const std::lock_guard lock(mutex_);
        script_.assign(std::make_move_iterator(results.begin()),
                       std::make_move_iterator(results.end()));
    }

    void set_default(PublishResult result)
    {
        const std::lock_guard lock(mutex_);
        default_ = std::move(result);
    }

    void close_gate()
    {
        const std::lock_guard lock(mutex_);
        gate_open_ = false;
    }

    // Lets the first `attempts` attempts pass, then closes the gate for the next one.
    void close_gate_after(std::size_t attempts)
    {
        const std::lock_guard lock(mutex_);
        close_gate_after_ = attempts;
    }

    void open_gate()
    {
        {
            const std::lock_guard lock(mutex_);
            gate_open_ = true;
        }
        changed_.notify_all();
    }

    [[nodiscard]] std::vector<Attempt> attempts() const
    {
        const std::lock_guard lock(mutex_);
        return attempts_;
    }

    // Attempts that entered publish (including one held at the gate).
    [[nodiscard]] std::size_t started() const
    {
        const std::lock_guard lock(mutex_);
        return started_;
    }

    [[nodiscard]] std::size_t publish_calls() const noexcept { return publish_calls_.load(); }
    [[nodiscard]] std::size_t encode_calls() const noexcept { return encode_calls_.load(); }

private:
    static output::EncodeResult encode_point(const domain::TelemetryPoint& point)
    {
        try {
            return output::EncodeResult{.message = {.destination = point.asset + "/" + point.tag,
                                                    .payload = domain::to_json(point).dump()},
                                        .error = {}};
        } catch (const std::exception& error) {
            return output::EncodeResult{
                .message = {}, .error = std::string{"cannot serialize point: "} + error.what()};
        }
    }

    PublishResult send(std::string_view destination, std::string_view payload)
    {
        std::unique_lock lock(mutex_);
        if (++started_ > close_gate_after_) {
            gate_open_ = false;
        }
        changed_.wait(lock, [this] { return gate_open_ || stopped_; });
        PublishResult result = default_;
        if (stopped_) {
            result = PublishResult::of(PublishStatus::Stopped, "publisher stopped");
        } else if (!script_.empty()) {
            result = std::move(script_.front());
            script_.pop_front();
        }
        attempts_.push_back(Attempt{.destination = std::string{destination},
                                    .payload = std::string{payload},
                                    .status = result.status,
                                    .thread = std::this_thread::get_id(),
                                    .at = Clock::now()});
        return result;
    }

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    output::PublisherStatusCallback callback_;
    std::deque<PublishResult> script_;
    PublishResult default_{PublishResult::of(PublishStatus::Delivered)};
    std::vector<Attempt> attempts_;
    std::size_t started_{0};
    bool gate_open_{true};
    std::size_t close_gate_after_{std::numeric_limits<std::size_t>::max()};
    bool stopped_{false};
    std::atomic<std::size_t> publish_calls_{0};
    mutable std::atomic<std::size_t> encode_calls_{0};
};

// Values (the JSON "value") of the payloads, in order; NaN for a payload that is not domain JSON.
std::vector<double> values_of(const std::vector<std::string>& payloads)
{
    std::vector<double> values;
    values.reserve(payloads.size());
    for (const auto& payload : payloads) {
        const auto json = nlohmann::json::parse(payload, nullptr, false);
        values.push_back(json.is_object() && json.contains("value") && json["value"].is_number()
                             ? json["value"].get<double>()
                             : std::numeric_limits<double>::quiet_NaN());
    }
    return values;
}

std::vector<std::string> payloads_of(const std::vector<Attempt>& attempts,
                                     std::optional<PublishStatus> status = PublishStatus::Delivered)
{
    std::vector<std::string> payloads;
    for (const auto& attempt : attempts) {
        if (!status || attempt.status == *status) {
            payloads.push_back(attempt.payload);
        }
    }
    return payloads;
}

std::vector<std::string> destinations_of(const std::vector<Attempt>& attempts)
{
    std::vector<std::string> destinations;
    destinations.reserve(attempts.size());
    for (const auto& attempt : attempts) {
        destinations.push_back(attempt.destination);
    }
    return destinations;
}

std::vector<PublishStatus> statuses_of(const std::vector<Attempt>& attempts)
{
    std::vector<PublishStatus> statuses;
    statuses.reserve(attempts.size());
    for (const auto& attempt : attempts) {
        statuses.push_back(attempt.status);
    }
    return statuses;
}

// (destination, payload) of every attempt, in order.
std::vector<std::pair<std::string, std::string>> messages_of(const std::vector<Attempt>& attempts)
{
    std::vector<std::pair<std::string, std::string>> messages;
    messages.reserve(attempts.size());
    for (const auto& attempt : attempts) {
        messages.emplace_back(attempt.destination, attempt.payload);
    }
    return messages;
}

std::vector<double> delivered_values(const FakePublisher& publisher)
{
    return values_of(payloads_of(publisher.attempts()));
}

// ---- Store --------------------------------------------------------------------------------------

struct StoreCall
{
    std::string operation;
    std::thread::id thread;
};

// Shared by a TestStore and the test; outlives the store, which the runtime closes in stop().
class StoreProbe
{
public:
    // Every later call of `operation` throws StoreError(kind) until heal(operation).
    void fail(const std::string& operation, persistence::StoreErrorKind kind)
    {
        const std::lock_guard lock(mutex_);
        faults_[operation] = kind;
    }

    void heal(const std::string& operation)
    {
        const std::lock_guard lock(mutex_);
        faults_.erase(operation);
    }

    void enter(const std::string& operation)
    {
        const std::lock_guard lock(mutex_);
        calls_.push_back(StoreCall{.operation = operation, .thread = std::this_thread::get_id()});
        if (const auto fault = faults_.find(operation); fault != faults_.end()) {
            throw persistence::StoreError(fault->second, 0, "injected " + operation + " failure");
        }
    }

    void record_enqueued(std::span<const persistence::NewMessage> messages)
    {
        const std::lock_guard lock(mutex_);
        for (const auto& message : messages) {
            enqueued_.emplace_back(std::string{message.topic}, std::string{message.payload});
        }
    }

    void forget_calls()
    {
        const std::lock_guard lock(mutex_);
        calls_.clear();
    }

    [[nodiscard]] std::vector<StoreCall> calls() const
    {
        const std::lock_guard lock(mutex_);
        return calls_;
    }

    [[nodiscard]] std::size_t count(std::string_view operation) const
    {
        const std::lock_guard lock(mutex_);
        return static_cast<std::size_t>(std::ranges::count_if(
            calls_, [&](const StoreCall& call) { return call.operation == operation; }));
    }

    // Calls that read or write the file (stats() and size() use in-memory counters only).
    [[nodiscard]] std::size_t io_calls() const
    {
        return count("enqueue") + count("enqueue_batch") + count("peek") + count("acknowledge") +
               count("record_attempt");
    }

    // (topic, payload) of every message written by enqueue_batch(), in order.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> enqueued() const
    {
        const std::lock_guard lock(mutex_);
        return enqueued_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<StoreCall> calls_;
    std::map<std::string, persistence::StoreErrorKind> faults_;
    std::vector<std::pair<std::string, std::string>> enqueued_;
};

class TestStore final : public persistence::IMessageStore
{
public:
    TestStore(persistence::MessageStoreOptions options, std::shared_ptr<StoreProbe> probe)
        : store_(std::move(options)), probe_(std::move(probe))
    {}

    persistence::EnqueueResult enqueue(std::string_view topic, std::string_view payload,
                                       persistence::StoreTimestamp created_at) override
    {
        probe_->enter("enqueue");
        return store_.enqueue(topic, payload, created_at);
    }

    std::vector<persistence::EnqueueResult>
    enqueue_batch(std::span<const persistence::NewMessage> messages) override
    {
        probe_->enter("enqueue_batch");
        auto results = store_.enqueue_batch(messages);
        probe_->record_enqueued(messages);
        return results;
    }

    [[nodiscard]] std::vector<persistence::StoredMessage>
    peek(std::size_t max_messages, persistence::MessageId after = 0) const override
    {
        probe_->enter("peek");
        return store_.peek(max_messages, after);
    }

    std::size_t acknowledge(std::span<const persistence::MessageId> ids) override
    {
        probe_->enter("acknowledge");
        return store_.acknowledge(ids);
    }

    std::size_t record_attempt(std::span<const persistence::MessageId> ids) override
    {
        probe_->enter("record_attempt");
        return store_.record_attempt(ids);
    }

    [[nodiscard]] std::size_t size() const override
    {
        probe_->enter("size");
        return store_.size();
    }

    [[nodiscard]] persistence::StoreStats stats() const override
    {
        probe_->enter("stats");
        return store_.stats();
    }

private:
    persistence::SqliteMessageStore store_;
    std::shared_ptr<StoreProbe> probe_;
};

// ---- Fixture ------------------------------------------------------------------------------------

struct RuntimeSetup
{
    bool with_store{true};
    std::size_t max_messages{1000};
    persistence::OverflowPolicy overflow{persistence::OverflowPolicy::DropOldest};
    std::chrono::milliseconds drain_timeout{2000ms};
    StoreForwardOptions store_forward{fast_store_forward()};
};

class StoreForwardRuntime : public ::testing::Test
{
protected:
    void SetUp() override
    {
        directory_ = std::filesystem::temp_directory_path() /
                     ("ieg-sf-" + std::to_string(::getpid()) + "-" +
                      ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(directory_);
        std::filesystem::create_directories(directory_);
        LogCapture::clear();
    }

    void TearDown() override
    {
        runtime_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    // Builds (replacing any previous one) a runtime around a new FakePublisher and, unless
    // setup.with_store is false, a TestStore on the test's store file.
    void make_runtime(const RuntimeSetup& setup = {})
    {
        runtime_.reset();
        setup_ = setup;
        auto publisher = std::make_unique<FakePublisher>();
        publisher_ = publisher.get();
        auto source =
            std::make_unique<NiceMock<acquisition::testing::MockAcquisitionSource>>(kSourceId);
        ON_CALL(*source, start(_, _))
            .WillByDefault(Invoke(
                [this](const std::vector<acquisition::Item>&, acquisition::Callbacks callbacks) {
                    callbacks_ = std::move(callbacks);
                }));
        std::vector<std::unique_ptr<acquisition::IAcquisitionSource>> sources;
        sources.push_back(std::move(source));
        std::unique_ptr<persistence::IMessageStore> store;
        if (setup.with_store) {
            probe_ = std::make_shared<StoreProbe>();
            store = std::make_unique<TestStore>(store_options(), probe_);
        }
        runtime_ = std::make_unique<GatewayRuntime>(
            test_config(), std::move(sources), std::move(publisher), std::move(store),
            RuntimeOptions{.queue_capacity = 100,
                           .drain_timeout = setup.drain_timeout,
                           .report_interval = 50ms,
                           .store_forward = setup.store_forward});
        if (probe_) {
            probe_->forget_calls(); // the constructor's snapshot ran on this (the owner) thread
        }
    }

    [[nodiscard]] persistence::MessageStoreOptions store_options() const
    {
        return persistence::MessageStoreOptions{.path = store_path(),
                                                .max_messages = setup_.max_messages,
                                                .max_bytes = 1'000'000,
                                                .overflow = setup_.overflow,
                                                .sync = persistence::SyncMode::Normal};
    }

    // Writes messages to the store file before a runtime opens it (a previous run's backlog).
    void prefill(const std::vector<std::pair<std::string, std::string>>& messages,
                 std::int64_t attempts_of_first = 0)
    {
        persistence::SqliteMessageStore store{store_options()};
        for (const auto& [topic, payload] : messages) {
            store.enqueue(topic, payload);
        }
        const auto first = store.peek(1);
        for (std::int64_t i = 0; i < attempts_of_first && !first.empty(); ++i) {
            store.record_attempt(first.front().id);
        }
    }

    // The store file's content; only while no runtime holds it (after stop()).
    [[nodiscard]] std::vector<persistence::StoredMessage> stored_messages() const
    {
        const persistence::SqliteMessageStore store{store_options()};
        return store.peek(10'000);
    }

    // Payloads of the store file's messages, in order; only while no runtime holds it.
    [[nodiscard]] std::vector<std::string> stored_payloads() const
    {
        std::vector<std::string> payloads;
        for (const auto& message : stored_messages()) {
            payloads.push_back(message.payload);
        }
        return payloads;
    }

    // Death-test body: replays a 3-message backlog, lets the broker acknowledge the first two and
    // holds the third, then dies before the replay batch is acknowledged in the store. Exit code
    // 0 only if it got that far.
    [[noreturn]] void crash_after_two_pubacks()
    {
        make_runtime();
        publisher().close_gate_after(2);
        start();
        connect();
        const bool held = eventually([&] { return publisher().started() == 3; });
        const bool unacknowledged = stats().delivered == 2 && stats().backlog_messages == 3;
        std::_Exit(held && unacknowledged ? 0 : 1);
    }

    void start() { runtime_->start(); }
    void connect() { publisher().report(output::PublisherState::Connected); }
    void disconnect() { publisher().report(output::PublisherState::Disconnected); }
    void stop() { runtime_->stop(); }

    // One valued update for the pressure item, delivered on its own adapter thread.
    void fire(double value)
    {
        std::thread adapter([this, value] {
            callbacks_.on_update(acquisition::Update{.source_id = kSourceId,
                                                     .item_id = 0,
                                                     .value = value,
                                                     .quality = domain::DataQuality::Good,
                                                     .source_timestamp = std::nullopt,
                                                     .native_status = 0U,
                                                     .diagnostic = {}});
        });
        adapter_threads_.insert(adapter.get_id());
        adapter.join();
    }

    void fire_all(std::initializer_list<double> values)
    {
        for (const double value : values) {
            fire(value);
        }
    }

    [[nodiscard]] RuntimeStats stats() const { return runtime_->stats(); }
    [[nodiscard]] FakePublisher& publisher() const { return *publisher_; }
    [[nodiscard]] StoreProbe& probe() const { return *probe_; }
    [[nodiscard]] GatewayRuntime& runtime() const { return *runtime_; }
    [[nodiscard]] std::filesystem::path store_path() const { return directory_ / "store.db"; }
    [[nodiscard]] const std::filesystem::path& directory() const { return directory_; }
    [[nodiscard]] const std::set<std::thread::id>& adapter_threads() const
    {
        return adapter_threads_;
    }

    // Stops the runtime and returns how long stop() took.
    Clock::duration timed_stop()
    {
        const auto before = Clock::now();
        stop();
        return Clock::now() - before;
    }

private:
    std::filesystem::path directory_;
    RuntimeSetup setup_;
    std::shared_ptr<StoreProbe> probe_;
    FakePublisher* publisher_{nullptr};
    acquisition::Callbacks callbacks_;
    std::set<std::thread::id> adapter_threads_;
    std::unique_ptr<GatewayRuntime> runtime_; // last: destroyed first
};

std::vector<double> values_of(const std::vector<persistence::StoredMessage>& messages)
{
    std::vector<std::string> payloads;
    payloads.reserve(messages.size());
    for (const auto& message : messages) {
        payloads.push_back(message.payload);
    }
    return values_of(payloads);
}

// ---- Persistence disabled and Direct mode ---------------------------------------------------

TEST_F(StoreForwardRuntime, WithoutAStoreTheMvp2LoopPublishesAndNothingIsStored)
{
    make_runtime({.with_store = false});
    start();
    connect();
    fire_all({1.0, 2.0});
    ASSERT_TRUE(eventually([&] { return stats().delivered == 2; }));
    EXPECT_EQ(publisher().publish_calls(), 2U);
    EXPECT_EQ(publisher().encode_calls(), 0U);
    stop();

    const auto final_stats = stats();
    const std::vector<std::uint64_t> store_counters{
        final_stats.stored,         final_stats.replayed,     final_stats.store_evicted,
        final_stats.store_rejected, final_stats.store_errors, final_stats.permanent_dropped,
        final_stats.backlog_bytes};
    EXPECT_EQ(store_counters, std::vector<std::uint64_t>(7, 0U));
    EXPECT_EQ(final_stats.backlog_messages, 0U);
    EXPECT_TRUE(std::filesystem::is_empty(directory())); // no store file
    EXPECT_FALSE(LogCapture::contains("persistence="));
}

TEST_F(StoreForwardRuntime, DirectModeDoesNoStoreIoWhileConnected)
{
    make_runtime();
    start();
    connect();
    fire_all({0.0, 1.0, 2.0, 3.0, 4.0});
    ASSERT_TRUE(eventually([&] { return stats().delivered == 5; }));
    EXPECT_EQ(probe().io_calls(), 0U);
    EXPECT_EQ(publisher().publish_calls(), 0U); // encode() + publish_encoded() only
    EXPECT_EQ(publisher().encode_calls(), 5U);
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 1, 2, 3, 4}));
    EXPECT_EQ(stats().stored, 0U);
    EXPECT_TRUE(LogCapture::contains("event=started") &&
                LogCapture::contains("persistence=enabled backlog_messages=0"));
}

// ---- Outage, reconnect, replay -----------------------------------------------------------------

TEST_F(StoreForwardRuntime, WhileDisconnectedPointsAreWrittenToTheStoreInBatches)
{
    make_runtime();
    start(); // never connected
    for (int i = 0; i < 20; ++i) {
        fire(i);
    }
    ASSERT_TRUE(eventually([&] { return stats().stored == 20; }));
    EXPECT_EQ(stats().backlog_messages, 20U);
    EXPECT_LT(probe().count("enqueue_batch"), 20U);
    EXPECT_EQ(stats().queue_dropped, 0U);
    EXPECT_TRUE(publisher().attempts().empty());
    EXPECT_TRUE(LogCapture::contains("event=store_forward_enter reason=disconnected"));
}

TEST_F(StoreForwardRuntime, ReconnectReplaysTheExactStoredBytesOldestFirst)
{
    make_runtime();
    start();
    fire_all({0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    ASSERT_TRUE(eventually([&] { return stats().stored == 10; }));
    const auto stored = probe().enqueued();

    connect();
    ASSERT_TRUE(
        eventually([&] { return stats().delivered == 10 && stats().backlog_messages == 0; }));
    const auto attempts = publisher().attempts();
    EXPECT_EQ(messages_of(attempts), stored); // byte-identical, same order
    EXPECT_EQ(values_of(payloads_of(attempts)),
              (std::vector<double>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));
    EXPECT_EQ(stats().replayed, 10U);
    EXPECT_TRUE(LogCapture::wait_for("event=store_forward_exit replayed=10", 2000ms));
}

TEST_F(StoreForwardRuntime, AfterTheReplayNewPointsArePublishedWithoutStoreIo)
{
    make_runtime();
    start();
    fire_all({0, 1});
    ASSERT_TRUE(eventually([&] { return stats().stored == 2; }));
    connect();
    ASSERT_TRUE(LogCapture::wait_for("event=store_forward_exit replayed=2", 2000ms));
    const auto io_calls = probe().io_calls();
    fire(2.0);
    ASSERT_TRUE(eventually([&] { return stats().delivered == 3; }));
    EXPECT_EQ(probe().io_calls(), io_calls);
}

TEST_F(StoreForwardRuntime, PointsAcquiredDuringTheReplayArePublishedAfterTheBacklog)
{
    make_runtime();
    start();
    fire_all({0, 1, 2, 3, 4});
    ASSERT_TRUE(eventually([&] { return stats().stored == 5; }));
    publisher().close_gate();
    connect();
    ASSERT_TRUE(eventually([&] { return publisher().started() >= 1; })); // replay of 0 is held
    fire_all({5, 6, 7, 8, 9});
    publisher().open_gate();
    ASSERT_TRUE(eventually([&] { return stats().delivered == 10; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));
}

TEST_F(StoreForwardRuntime, BacklogOfAPreviousRunIsPublishedBeforeNewPoints)
{
    prefill({{"old/0", "a"}, {"old/1", "b"}, {"old/2", "c"}});
    make_runtime();
    EXPECT_EQ(stats().backlog_messages, 3U);
    start();
    EXPECT_TRUE(
        LogCapture::wait_for("event=store_forward_enter reason=backlog_at_startup", 2000ms));
    fire_all({10.0, 11.0}); // acquired before the first connection
    connect();
    ASSERT_TRUE(eventually([&] { return stats().delivered == 5; }));
    const auto attempts = publisher().attempts();
    EXPECT_EQ(destinations_of(attempts),
              (std::vector<std::string>{"old/0", "old/1", "old/2", kPressure, kPressure}));
    EXPECT_EQ(payloads_of(attempts)[0], "a");
    EXPECT_EQ(values_of(payloads_of(attempts))[4], 11.0);
}

// ---- Publish failures ---------------------------------------------------------------------------

TEST_F(StoreForwardRuntime, RetryableFailuresAreRetriedWithBackoffUntilDelivered)
{
    make_runtime();
    start();
    connect();
    publisher().script({result_of(PublishStatus::Unavailable), result_of(PublishStatus::Timeout),
                        rejected(RetryDisposition::Retryable),
                        result_of(PublishStatus::NotConnected)});
    fire(1.0);
    ASSERT_TRUE(eventually([&] { return stats().delivered == 1; }));
    const auto attempts = publisher().attempts();
    ASSERT_EQ(attempts.size(), 5U);
    EXPECT_EQ(statuses_of(attempts),
              (std::vector<PublishStatus>{PublishStatus::Unavailable, PublishStatus::Timeout,
                                          PublishStatus::Rejected, PublishStatus::NotConnected,
                                          PublishStatus::Delivered}));
    EXPECT_EQ(payloads_of(attempts, std::nullopt),
              std::vector<std::string>(5, attempts.front().payload)); // the same message
    EXPECT_GE(attempts[1].at - attempts[0].at, 20ms);                 // retry_initial_delay
    const auto final_stats = stats();
    EXPECT_EQ((std::vector<std::uint64_t>{final_stats.unavailable, final_stats.timeout,
                                          final_stats.rejected, final_stats.not_connected,
                                          final_stats.permanent_dropped}),
              (std::vector<std::uint64_t>{1, 1, 1, 1, 0}));
    EXPECT_TRUE(LogCapture::contains("event=publish_failed status=Unavailable"));
    EXPECT_TRUE(LogCapture::wait_for("event=publish_recovered", 2000ms));
}

TEST_F(StoreForwardRuntime, RetryableFailureDuringReplayKeepsTheMessageAtTheHead)
{
    make_runtime();
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().stored == 3; }));
    publisher().script({result_of(PublishStatus::Timeout)});
    connect();
    ASSERT_TRUE(
        eventually([&] { return stats().delivered == 3 && stats().backlog_messages == 0; }));
    EXPECT_EQ(values_of(payloads_of(publisher().attempts(), std::nullopt)),
              (std::vector<double>{0, 0, 1, 2}));
    EXPECT_GE(probe().count("record_attempt"), 1U); // the Timeout counts towards max_attempts
}

TEST_F(StoreForwardRuntime, PermanentFailuresFromTheStoreAreDeletedAndTheReplayContinues)
{
    make_runtime();
    start();
    fire_all({0, 1, 2, 3, 4});
    ASSERT_TRUE(eventually([&] { return stats().stored == 5; }));
    publisher().script({result_of(PublishStatus::Delivered), rejected(RetryDisposition::Permanent),
                        result_of(PublishStatus::InvalidPoint)});
    connect();
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(publisher().attempts().size(), 5U); // each message exactly once
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 3, 4}));
    EXPECT_EQ(stats().permanent_dropped, 2U);
    EXPECT_EQ(stats().replayed, 3U);
    EXPECT_TRUE(LogCapture::contains("source=store action=dropped"));
}

TEST_F(StoreForwardRuntime, UnencodablePointIsDroppedAndNeverStored)
{
    make_runtime();
    start();
    fire(std::numeric_limits<double>::quiet_NaN());
    fire(1.0);
    ASSERT_TRUE(eventually([&] { return stats().stored == 1; }));
    EXPECT_EQ(stats().invalid_point, 1U);
    EXPECT_EQ(stats().permanent_dropped, 1U);
    EXPECT_EQ(probe().enqueued().size(), 1U);
    EXPECT_TRUE(LogCapture::contains("status=InvalidPoint"));
}

// ---- Attempt cap (D17) --------------------------------------------------------------------------

RuntimeSetup with_max_attempts(std::int64_t max_attempts)
{
    RuntimeSetup setup;
    setup.store_forward.max_attempts = max_attempts;
    return setup;
}

TEST_F(StoreForwardRuntime, StoredMessageIsDroppedAfterMaxAttemptsThatReachedTheBroker)
{
    make_runtime(with_max_attempts(3));
    start();
    fire_all({0, 1});
    ASSERT_TRUE(eventually([&] { return stats().stored == 2; }));
    publisher().script({result_of(PublishStatus::Timeout), rejected(RetryDisposition::Retryable),
                        result_of(PublishStatus::Timeout)});
    connect();
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(values_of(payloads_of(publisher().attempts(), std::nullopt)),
              (std::vector<double>{0, 0, 0, 1}));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{1}));
    EXPECT_EQ(stats().permanent_dropped, 1U);
    EXPECT_TRUE(LogCapture::contains("event=message_dropped reason=max_attempts attempts=3"));
}

TEST_F(StoreForwardRuntime, FailuresThatNeverReachedTheBrokerDoNotCountTowardsTheCap)
{
    make_runtime(with_max_attempts(2));
    start();
    fire(0);
    ASSERT_TRUE(eventually([&] { return stats().stored == 1; }));
    publisher().script(
        {result_of(PublishStatus::Unavailable), result_of(PublishStatus::Unavailable),
         result_of(PublishStatus::NotConnected), result_of(PublishStatus::Unavailable)});
    connect();
    ASSERT_TRUE(eventually([&] { return stats().delivered == 1; }));
    EXPECT_EQ(publisher().attempts().size(), 5U);
    EXPECT_EQ(stats().permanent_dropped, 0U);
    EXPECT_EQ(probe().count("record_attempt"), 0U);
}

TEST_F(StoreForwardRuntime, AttemptsRecordedByAPreviousRunCountTowardsTheCap)
{
    prefill({{"old/0", "a"}, {"old/1", "b"}}, 2);
    make_runtime(with_max_attempts(3));
    start();
    publisher().script({result_of(PublishStatus::Timeout)});
    connect();
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(destinations_of(publisher().attempts()),
              (std::vector<std::string>{"old/0", "old/1"}));
    EXPECT_EQ(stats().permanent_dropped, 1U);
}

TEST_F(StoreForwardRuntime, LivePointIsDroppedAfterMaxAttempts)
{
    make_runtime(with_max_attempts(2));
    start();
    connect();
    publisher().script({result_of(PublishStatus::Timeout), result_of(PublishStatus::Timeout)});
    fire(0);
    ASSERT_TRUE(eventually([&] { return stats().permanent_dropped == 1; }));
    fire(1);
    ASSERT_TRUE(eventually([&] { return stats().delivered == 1; }));
    EXPECT_EQ(values_of(payloads_of(publisher().attempts(), std::nullopt)),
              (std::vector<double>{0, 0, 1}));
}

// ---- Replay pause (D19) -------------------------------------------------------------------------

RuntimeSetup with_pause_threshold(std::size_t threshold)
{
    RuntimeSetup setup;
    setup.store_forward.permanent_pause_threshold = threshold;
    setup.store_forward.retry_max_delay = 300ms; // also the pause length
    return setup;
}

TEST_F(StoreForwardRuntime, ConsecutivePermanentRejectionsPauseTheReplayInsteadOfDroppingMore)
{
    make_runtime(with_pause_threshold(3));
    start();
    fire_all({0, 1, 2, 3, 4, 5});
    ASSERT_TRUE(eventually([&] { return stats().stored == 6; }));
    publisher().set_default(rejected(RetryDisposition::Permanent));
    connect();
    ASSERT_TRUE(LogCapture::wait_for("event=replay_paused", 2000ms));
    EXPECT_EQ(stats().permanent_dropped, 2U); // 0 and 1; message 2 is kept
    EXPECT_EQ(publisher().attempts().size(), 3U);
    std::this_thread::sleep_for(100ms); // within the pause: no attempt
    EXPECT_EQ(publisher().attempts().size(), 3U);

    fire(100.0); // stored while paused
    ASSERT_TRUE(eventually([&] { return stats().stored == 7; }));
    publisher().set_default(result_of(PublishStatus::Delivered));
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{2, 3, 4, 5, 100}));
    EXPECT_EQ(stats().permanent_dropped, 2U);
    EXPECT_TRUE(LogCapture::contains("event=replay_resumed"));
}

TEST_F(StoreForwardRuntime, InvalidPointsNeverPauseTheReplay)
{
    make_runtime(with_pause_threshold(2));
    start();
    fire_all({0, 1, 2, 3});
    ASSERT_TRUE(eventually([&] { return stats().stored == 4; }));
    publisher().set_default(result_of(PublishStatus::InvalidPoint));
    connect();
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(stats().permanent_dropped, 4U);
    EXPECT_FALSE(LogCapture::contains("event=replay_paused"));
}

TEST_F(StoreForwardRuntime, PermanentRejectionsOfLivePointsAlsoPauseAndKeepThePoint)
{
    make_runtime(with_pause_threshold(2));
    start();
    connect();
    publisher().set_default(rejected(RetryDisposition::Permanent));
    fire(0);
    ASSERT_TRUE(eventually([&] { return stats().permanent_dropped == 1; }));
    fire(1);
    ASSERT_TRUE(LogCapture::wait_for("event=replay_paused", 2000ms));
    ASSERT_TRUE(eventually([&] { return stats().stored == 1; })); // point 1 kept in the store
    EXPECT_EQ(stats().permanent_dropped, 1U);
}

// ---- Store errors (D11) -------------------------------------------------------------------------

TEST_F(StoreForwardRuntime, DiskFullSwitchesToMemoryOnlyAndTheStoreIsRetried)
{
    make_runtime();
    probe().fail("enqueue_batch", persistence::StoreErrorKind::Full);
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().store_errors >= 1; }));
    EXPECT_TRUE(LogCapture::wait_for("event=store_error op=enqueue kind=Full", 2000ms));
    EXPECT_EQ(stats().stored, 0U);

    connect(); // memory-only: the points held in memory are published directly
    ASSERT_TRUE(eventually([&] { return stats().delivered == 3; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 1, 2}));

    probe().heal("enqueue_batch");
    ASSERT_TRUE(LogCapture::wait_for("event=store_recovered", 2000ms));
    disconnect();
    fire(3);
    ASSERT_TRUE(eventually([&] { return stats().stored == 1; })); // the store is used again
}

TEST_F(StoreForwardRuntime, ReadErrorDuringReplayLetsLiveDataFlowUntilTheStoreRecovers)
{
    prefill({{"old/0", "a"}, {"old/1", "b"}});
    make_runtime();
    probe().fail("peek", persistence::StoreErrorKind::Io);
    start();
    connect();
    ASSERT_TRUE(LogCapture::wait_for("event=store_error op=peek kind=Io", 2000ms));
    fire(1.0);
    ASSERT_TRUE(eventually([&] { return stats().delivered == 1; }));
    EXPECT_EQ(destinations_of(publisher().attempts()), (std::vector<std::string>{kPressure}));

    probe().heal("peek");
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(destinations_of(publisher().attempts()),
              (std::vector<std::string>{kPressure, "old/0", "old/1"}));
    EXPECT_TRUE(LogCapture::contains("event=store_recovered"));
}

TEST_F(StoreForwardRuntime, FailedAcknowledgeIsRetriedWithoutRepublishingTheBatch)
{
    // A store that can be read but not written (disk full): the delivered batch must not be
    // replayed again and again while its acknowledge keeps failing.
    make_runtime();
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().stored == 3; }));
    probe().fail("acknowledge", persistence::StoreErrorKind::Full);
    connect();
    ASSERT_TRUE(eventually([&] { return stats().delivered == 3; }));
    ASSERT_TRUE(eventually([&] { return probe().count("acknowledge") >= 4; })); // retried
    EXPECT_EQ(publisher().attempts().size(), 3U); // nothing republished
    EXPECT_FALSE(LogCapture::contains("event=store_recovered"));

    probe().heal("acknowledge");
    ASSERT_TRUE(LogCapture::wait_for("event=store_recovered", 2000ms));
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 1, 2})); // exactly once
    EXPECT_TRUE(LogCapture::contains("probe=write"));
    EXPECT_EQ(stats().replayed, 3U);
}

TEST_F(StoreForwardRuntime, ReadOnlyRecoveryDoesNotResetTheStoreBackoff)
{
    make_runtime();
    probe().fail("enqueue_batch", persistence::StoreErrorKind::Full);
    start();
    fire(0); // the spill fails: the first store error retries after the initial 20 ms
    ASSERT_TRUE(LogCapture::wait_for("event=store_error op=enqueue", 2000ms));
    connect(); // memory-only publishes the point; with nothing to write the probe is a read
    ASSERT_TRUE(LogCapture::wait_for("probe=read", 2000ms));
    disconnect();
    fire(1); // the next write fails again: the backoff continues instead of restarting
    ASSERT_TRUE(eventually([] { return LogCapture::count("event=store_error op=enqueue") >= 2; }));
    const auto errors = LogCapture::matching({"event=store_error op=enqueue"});
    EXPECT_NE(errors.front().find("retry in 20 ms"), std::string::npos) << errors.front();
    EXPECT_EQ(errors.back().find("retry in 20 ms"), std::string::npos) << errors.back();
}

TEST_F(StoreForwardRuntime, FailedRecordAttemptIsNotAWriteRecovery)
{
    auto setup = RuntimeSetup{};
    setup.store_forward.spill_interval = 500ms; // time to disconnect before the first spill
    make_runtime(setup);
    probe().fail("enqueue_batch", persistence::StoreErrorKind::Full);
    probe().fail("record_attempt", persistence::StoreErrorKind::Full);
    start();
    connect();
    publisher().script({result_of(PublishStatus::Timeout)}); // counts as an attempt
    fire(0);
    ASSERT_TRUE(eventually([&] { return stats().timeout == 1; }));
    disconnect(); // the point stays pending (one attempt); memory-only will not publish it
    ASSERT_TRUE(LogCapture::wait_for("event=store_error op=enqueue", 2000ms));
    probe().heal("enqueue_batch");
    // The next probe stores the point but its record_attempt fails: not a recovery. A later
    // read-only probe may recover (and does not reset the store backoff).
    ASSERT_TRUE(eventually([&] { return stats().stored == 1; }));
    ASSERT_TRUE(LogCapture::wait_for("event=store_recovered", 2000ms));
    EXPECT_TRUE(LogCapture::matching({"event=store_recovered", "probe=write"}).empty());
    EXPECT_GE(probe().count("record_attempt"), 1U);
}

TEST_F(StoreForwardRuntime, RetryableFailureOfThePauseProbeKeepsThePauseInterval)
{
    make_runtime(with_pause_threshold(2)); // pause length 300 ms
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().stored == 3; }));
    publisher().set_default(rejected(RetryDisposition::Permanent));
    connect();
    ASSERT_TRUE(LogCapture::wait_for("event=replay_paused", 2000ms));
    publisher().set_default(result_of(PublishStatus::Unavailable)); // not an attempt
    // Attempts 0 and 1 were the rejections; 2 and 3 are the first two probes.
    ASSERT_TRUE(eventually([&] { return publisher().attempts().size() >= 4; }));
    const auto attempts = publisher().attempts();
    EXPECT_EQ(attempts[2].status, PublishStatus::Unavailable);
    EXPECT_GE(attempts[3].at - attempts[2].at, 250ms); // not the 20 ms backoff
}

TEST_F(StoreForwardRuntime, PauseEndsWhenTheProbedMessageIsDeleted)
{
    auto setup = with_pause_threshold(2);
    setup.store_forward.max_attempts = 1;
    make_runtime(setup);
    start();
    fire_all({0, 1});
    ASSERT_TRUE(eventually([&] { return stats().stored == 2; }));
    publisher().set_default(rejected(RetryDisposition::Permanent));
    connect();
    ASSERT_TRUE(LogCapture::wait_for("event=replay_paused", 2000ms)); // 0 dropped, 1 kept
    publisher().set_default(result_of(PublishStatus::Timeout)); // the probe reaches max_attempts
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    // Back to Direct without waiting for a new point.
    ASSERT_TRUE(LogCapture::wait_for("event=store_forward_exit", 2000ms));
    EXPECT_TRUE(LogCapture::contains("event=replay_resumed"));
}

TEST_F(StoreForwardRuntime, RetriedPublishesDoNotMakeTheSummaryAWarning)
{
    make_runtime();
    start();
    connect();
    publisher().script({result_of(PublishStatus::Timeout), result_of(PublishStatus::Timeout)});
    fire(0);
    ASSERT_TRUE(eventually([&] { return stats().delivered == 1; }));
    ASSERT_TRUE(eventually([&] { return stats().timeout == 2; }));
    std::this_thread::sleep_for(200ms); // several 50 ms summaries
    // Nothing was lost, so every summary is a debug line (not captured).
    EXPECT_EQ(LogCapture::count("event=telemetry_summary"), 0U);
}

TEST_F(StoreForwardRuntime, PointsLostWhileMemoryOnlyAreCountedAndWarned)
{
    make_runtime();
    probe().fail("enqueue_batch", persistence::StoreErrorKind::Full);
    probe().fail("peek", persistence::StoreErrorKind::Full); // keep the store down
    start();
    fire(0);
    ASSERT_TRUE(LogCapture::wait_for("event=store_error", 2000ms));
    publisher().set_default(result_of(PublishStatus::Timeout));
    connect(); // memory-only: one attempt, then the point is dropped
    ASSERT_TRUE(eventually([&] { return stats().memory_only_dropped == 1; }));
    EXPECT_EQ(stats().permanent_dropped, 0U);
    ASSERT_TRUE(eventually([] {
        return !LogCapture::matching({"event=telemetry_summary", "memory_only_dropped=1"}).empty();
    }));
}

// ---- Overflow -----------------------------------------------------------------------------------

TEST_F(StoreForwardRuntime, DropOldestKeepsTheNewestPointsWithinTheStoreLimit)
{
    make_runtime({.max_messages = 3});
    start();
    fire_all({0, 1, 2, 3, 4});
    ASSERT_TRUE(eventually([&] { return stats().store_evicted == 2; }));
    EXPECT_EQ(stats().backlog_messages, 3U);
    EXPECT_TRUE(LogCapture::contains("event=store_full policy=drop_oldest"));
    connect();
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{2, 3, 4}));
}

TEST_F(StoreForwardRuntime, RejectNewKeepsTheOldestPointsWithinTheStoreLimit)
{
    RuntimeSetup setup{.max_messages = 3, .overflow = persistence::OverflowPolicy::RejectNew};
    // One spill of all five points, triggered by size rather than by the clock: otherwise a slow
    // fire_all() splits them into two batches, and only the first rejection is logged (by design).
    setup.store_forward.spill_batch = 5;
    setup.store_forward.spill_interval = 10s;
    make_runtime(setup);
    start();
    fire_all({0, 1, 2, 3, 4});
    ASSERT_TRUE(eventually([&] { return stats().store_rejected == 2; }));
    EXPECT_EQ(stats().backlog_messages, 3U);
    EXPECT_TRUE(LogCapture::contains("event=store_rejected messages=2"));
    connect();
    ASSERT_TRUE(eventually([&] { return stats().backlog_messages == 0; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 1, 2}));
}

// ---- Shutdown -----------------------------------------------------------------------------------

TEST_F(StoreForwardRuntime, ShutdownWhileDisconnectedStoresEverythingWithoutWaiting)
{
    make_runtime({.drain_timeout = 5000ms});
    start();
    fire_all({0, 1, 2});
    EXPECT_LT(timed_stop(), 1s);
    EXPECT_EQ(stats().shutdown_dropped, 0U);
    EXPECT_EQ(stats().stored, 3U);
    EXPECT_EQ(values_of(stored_messages()), (std::vector<double>{0, 1, 2}));
}

TEST_F(StoreForwardRuntime, DrainDeadlineStoresTheInterruptedAndTheQueuedPoints)
{
    make_runtime({.drain_timeout = 300ms});
    start();
    connect();
    publisher().close_gate();
    fire(0);
    ASSERT_TRUE(eventually([&] { return publisher().started() == 1; }));
    fire_all({1, 2});
    const auto took = timed_stop();
    EXPECT_GE(took, 300ms);
    EXPECT_LT(took, 2s);
    const auto final_stats = stats();
    EXPECT_EQ(final_stats.stopped_in_flight, 1U); // counted once
    EXPECT_EQ(final_stats.shutdown_dropped, 0U);
    EXPECT_EQ(final_stats.delivered, 0U);
    EXPECT_EQ(values_of(stored_messages()), (std::vector<double>{0, 1, 2}));
}

TEST_F(StoreForwardRuntime, InterruptedReplayIsPublishedAgainByTheNextRun)
{
    make_runtime({.drain_timeout = 300ms});
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().stored == 3; }));
    publisher().close_gate();
    connect();
    ASSERT_TRUE(eventually([&] { return publisher().started() == 1; }));
    stop();
    EXPECT_EQ(stats().stopped_in_flight, 1U);
    EXPECT_EQ(stats().backlog_messages, 3U); // nothing acknowledged without Delivered

    make_runtime();
    start();
    connect();
    ASSERT_TRUE(eventually([&] { return stats().delivered == 3; }));
    EXPECT_EQ(delivered_values(publisher()), (std::vector<double>{0, 1, 2}));
}

// At-least-once across a crash: the broker acknowledged (PUBACK) the first replayed messages, but
// the process died before the store acknowledge, which runs once per replay batch (D5). The next
// run publishes them again (duplicates, at most replay_batch), and loses none.
TEST_F(StoreForwardRuntime, CrashAfterPubackBeforeTheStoreAcknowledgeRepublishesTheMessages)
{
    prefill({{kPressure, "a"}, {kPressure, "b"}, {kPressure, "c"}});
    EXPECT_EXIT(crash_after_two_pubacks(), ::testing::ExitedWithCode(0), "");

    EXPECT_EQ(stored_payloads(), (std::vector<std::string>{"a", "b", "c"}));
    make_runtime();
    start();
    connect();
    ASSERT_TRUE(
        eventually([&] { return stats().delivered == 3 && stats().backlog_messages == 0; }));
    EXPECT_EQ(payloads_of(publisher().attempts()), (std::vector<std::string>{"a", "b", "c"}));
}

TEST_F(StoreForwardRuntime, ShutdownInStoreAndForwardModeStoresWithoutReplaying)
{
    RuntimeSetup setup;
    setup.store_forward.retry_initial_delay = 5000ms;
    setup.store_forward.retry_max_delay = 5000ms;
    make_runtime(setup);
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().stored == 3; }));
    publisher().script({result_of(PublishStatus::Timeout)});
    connect();
    ASSERT_TRUE(eventually([&] { return publisher().attempts().size() == 1; })); // backing off
    fire(3);
    EXPECT_LT(timed_stop(), 1s);
    EXPECT_EQ(publisher().attempts().size(), 1U);
    EXPECT_EQ(stats().shutdown_dropped, 0U);
    EXPECT_EQ(values_of(stored_messages()), (std::vector<double>{0, 1, 2, 3}));
}

TEST_F(StoreForwardRuntime, PointsThatCannotBeStoredAtShutdownAreCounted)
{
    make_runtime();
    probe().fail("enqueue_batch", persistence::StoreErrorKind::Io);
    start();
    fire_all({0, 1, 2});
    stop();
    EXPECT_EQ(stats().shutdown_dropped, 3U);
    EXPECT_TRUE(LogCapture::contains("event=shutdown_not_stored points=3"));
}

// ---- Threads, stats and logs --------------------------------------------------------------------

TEST_F(StoreForwardRuntime, OnlyTheConsumerThreadTouchesTheStore)
{
    make_runtime();
    start();
    fire_all({0, 1, 2, 3, 4});
    ASSERT_TRUE(eventually([&] { return stats().stored == 5; }));
    connect();
    ASSERT_TRUE(eventually([&] { return stats().delivered == 5; }));
    stop();

    const auto consumer = publisher().attempts().front().thread;
    std::set<std::thread::id> store_threads;
    for (const auto& call : probe().calls()) {
        store_threads.insert(call.thread);
    }
    EXPECT_EQ(store_threads, std::set<std::thread::id>{consumer});
    EXPECT_NE(consumer, std::this_thread::get_id());
    EXPECT_FALSE(adapter_threads().contains(consumer));
}

TEST_F(StoreForwardRuntime, StatsAndTheSummaryReportTheBacklog)
{
    make_runtime();
    start();
    fire_all({0, 1, 2});
    ASSERT_TRUE(eventually([&] { return stats().stored == 3; }));
    // A lost point makes the summary a warning (loss-free summaries are debug lines).
    fire(std::numeric_limits<double>::quiet_NaN());
    std::uint64_t bytes = 0;
    for (const auto& [topic, payload] : probe().enqueued()) {
        bytes += topic.size() + payload.size();
    }
    EXPECT_EQ(stats().backlog_messages, 3U);
    EXPECT_EQ(stats().backlog_bytes, bytes);
    ASSERT_TRUE(eventually([] {
        return !LogCapture::matching({"event=telemetry_summary", "mode=store_forward",
                                      "permanent_dropped=1", "backlog_messages=3"})
                    .empty();
    }));
    stop();
    EXPECT_TRUE(LogCapture::contains("stored=3"));
}

TEST_F(StoreForwardRuntime, WithoutAStoreTheSummaryHasNoStoreFields)
{
    make_runtime({.with_store = false});
    start();
    connect();
    fire(std::numeric_limits<double>::quiet_NaN()); // InvalidPoint: the summary is a warning
    ASSERT_TRUE(eventually([] { return LogCapture::count("event=telemetry_summary") >= 1; }));
    stop();
    const auto summaries = LogCapture::matching({"event=telemetry_summary"});
    EXPECT_TRUE(std::ranges::none_of(summaries, [](const std::string& line) {
        return line.find("mode=") != std::string::npos ||
               line.find("backlog_messages=") != std::string::npos;
    }));
    EXPECT_TRUE(LogCapture::matching({"event=stopped", "stored="}).empty());
}

TEST_F(StoreForwardRuntime, RejectsInvalidStoreForwardOptions)
{
    const auto rejected_options = [this](const StoreForwardOptions& options) {
        try {
            make_runtime({.store_forward = options});
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    auto zero_batch = fast_store_forward();
    zero_batch.spill_batch = 0;
    auto backwards_delays = fast_store_forward();
    backwards_delays.retry_max_delay = 1ms;
    auto negative_cap = fast_store_forward();
    negative_cap.max_attempts = -1;
    EXPECT_TRUE(rejected_options(zero_batch));
    EXPECT_TRUE(rejected_options(backwards_delays));
    EXPECT_TRUE(rejected_options(negative_cap));
    EXPECT_FALSE(rejected_options(fast_store_forward()));
}

} // namespace
} // namespace ieg::runtime
