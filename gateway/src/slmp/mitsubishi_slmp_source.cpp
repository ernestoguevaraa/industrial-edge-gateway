#include "ieg/slmp/mitsubishi_slmp_source.hpp"

#include "slmp/d_read_plan.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <format>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace ieg::slmp {
namespace {

using acquisition::ConnectionState;
using acquisition::Update;
using detail::DReadBlock;
using detail::PlannedPoint;

void append_invalid_argument(std::string& errors, const auto& check)
{
    try {
        check();
    } catch (const std::invalid_argument& error) {
        errors += "\n - ";
        errors += error.what();
    }
}

void validate_points(const SlmpSourceConfig& config, std::string& errors)
{
    std::set<std::string> locators;
    for (const auto& configured : config.points) {
        if (configured.locator.empty()) {
            errors += "\n - every point needs a non-empty locator";
            continue;
        }
        if (!locators.insert(configured.locator).second) {
            errors += std::format("\n - duplicate point locator '{}'", configured.locator);
        }
        if (const auto problem = validate_point(configured.point)) {
            errors += std::format("\n - point '{}': {}", configured.locator, to_string(*problem));
        }
        if (const auto problem = validate_point_range(configured.point, config.client.limits)) {
            errors += std::format("\n - point '{}' (D{}, {}): {}", configured.locator,
                                  configured.point.address, to_string(configured.point.type),
                                  to_string(*problem));
        }
    }
}

void validate_construction(const SlmpSourceConfig& config, const SlmpSourceOptions& options)
{
    std::string errors;
    if (config.source_id.empty()) {
        errors += "\n - source_id must not be empty";
    }
    if (config.points.empty()) {
        errors += "\n - the source needs at least one point";
    }
    if (config.poll_interval <= std::chrono::milliseconds::zero()) {
        errors += "\n - poll_interval must be positive";
    } else if (config.client.timeout > config.poll_interval) {
        errors += "\n - the client timeout must not exceed poll_interval";
    }
    append_invalid_argument(errors, [&config] { validate_options(config.client); });
    append_invalid_argument(errors, [&options] { validate_policy(options.retry); });
    if (!std::isfinite(options.backoff_jitter) || options.backoff_jitter < 0.0 ||
        options.backoff_jitter >= 1.0) {
        errors += "\n - backoff_jitter must be in [0, 1)";
    }
    validate_points(config, errors);
    if (!errors.empty()) {
        throw std::invalid_argument("invalid MitsubishiSlmpSource configuration:" + errors);
    }
}

std::string describe(const SlmpError& error)
{
    return std::format("{}: {}", diagnostic(error), error.detail);
}

} // namespace

SteadySlmpSourceClock::time_point SteadySlmpSourceClock::now()
{
    return std::chrono::steady_clock::now();
}

bool SteadySlmpSourceClock::wait_until(time_point deadline, const std::stop_token& stop)
{
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    // Returns early (and only) when stop is requested; the predicate never becomes true.
    static_cast<void>(wake.wait_until(lock, stop, deadline, [] { return false; }));
    return !stop.stop_requested();
}

// ---- Worker: everything that runs on the owner thread --------------------------------------

class MitsubishiSlmpSource::Worker
{
public:
    Worker(const SlmpSourceConfig& config, SlmpClientFactory factory,
           const SlmpSourceOptions& options, std::shared_ptr<ISlmpSourceClock> clock,
           std::vector<PlannedPoint> points, acquisition::Callbacks callbacks)
        : source_id_(config.source_id), poll_interval_(config.poll_interval),
          factory_(std::move(factory)), options_(options), clock_(std::move(clock)),
          points_(std::move(points)),
          plan_(detail::plan_d_reads(points_,
                                     {.max_words_per_read = config.client.limits.max_words_per_read,
                                      .max_gap_words = options.max_gap_words})),
          callbacks_(std::move(callbacks)),
          rng_(options.jitter_seed.value_or(std::random_device{}()))
    {}

    // The worker thread holds a raw pointer to this object: it must never be copied or moved.
    ~Worker() = default;
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    Worker(Worker&&) = delete;
    Worker& operator=(Worker&&) = delete;

    void run(const std::stop_token& stop) noexcept
    {
        try {
            run_loop(stop);
        } catch (...) {
            // Only a throwing callback (a contract violation) or allocation failure gets here.
            std::terminate();
        }
    }

private:
    enum class CycleOutcome : std::uint8_t
    {
        Completed,      // every block was attempted on a live connection
        ConnectionLost, // a connection failure ended the cycle; reconnect at the next one
        Stopped,
    };

    struct CycleResult
    {
        CycleOutcome outcome{CycleOutcome::Completed};
        bool any_success{false};
    };

    void run_loop(const std::stop_token& stop)
    {
        std::unique_ptr<ISlmpClient> client;
        unsigned failed_cycles = 0;
        grid_ = clock_->now();
        while (!stop.stop_requested()) {
            bool failed = true;
            if (prepare_client(client)) {
                const auto result = run_cycle(*client, stop);
                if (result.outcome == CycleOutcome::Stopped) {
                    break;
                }
                failed = !result.any_success;
            }
            failed_cycles = failed ? failed_cycles + 1 : 0;
            if (!wait_next_cycle(failed_cycles, stop)) {
                break;
            }
        }
        if (client) {
            client->close(); // deliberate stop: no Disconnected status
        }
    }

    // Creates the client if needed and connects it if it is closed.
    bool prepare_client(std::unique_ptr<ISlmpClient>& client)
    {
        if (!client) {
            std::string problem;
            try {
                client = factory_();
                if (!client) {
                    problem = "the client factory returned no client";
                }
            } catch (const std::exception& error) {
                problem = error.what();
            } catch (...) {
                problem = "unknown exception";
            }
            if (!client) {
                report(ConnectionState::Disconnected, "client_error: " + problem);
                return false;
            }
        }
        if (client->is_open()) {
            return true;
        }
        report(ConnectionState::Connecting, "");
        const auto opened = client->open();
        if (!opened.ok()) {
            report(ConnectionState::Disconnected, describe(opened.error()));
            return false;
        }
        return true;
    }

    CycleResult run_cycle(ISlmpClient& client, const std::stop_token& stop)
    {
        CycleResult result;
        const RetryWait wait = [this, &stop](std::chrono::milliseconds delay) {
            if (delay <= std::chrono::milliseconds::zero()) {
                return !stop.stop_requested();
            }
            return clock_->wait_until(clock_->now() + delay, stop);
        };
        // Immediate reconnect after a stale connection (nothing was sent).
        const ReopenClient reopen = [this, &client](const SlmpError& cause) {
            report(ConnectionState::Connecting, "reconnecting after " + describe(cause));
            return client.open();
        };
        for (std::size_t index = 0; index < plan_.size(); ++index) {
            if (stop.stop_requested()) {
                result.outcome = CycleOutcome::Stopped;
                return result;
            }
            const auto& block = plan_[index];
            words_.assign(block.count, 0);
            const auto read =
                read_d_words_with_retry(client, block.start, words_, options_.retry, wait, reopen);
            if (read.stopped) {
                result.outcome = CycleOutcome::Stopped;
                return result;
            }
            if (read.result.ok()) {
                result.any_success = true;
                report(ConnectionState::Connected, "");
                emit_decoded(block);
                continue;
            }
            const SlmpError& error = read.result.error();
            if (read.action == RetryAction::NextCycle || read.action == RetryAction::Abandon) {
                // The connection is intact: an end code (the PLC did answer) or a request that
                // can never succeed. Only this block is affected.
                if (error.kind == SlmpErrorKind::EndCode) {
                    report(ConnectionState::Connected, "");
                }
                emit_failure(block, error);
                continue;
            }
            // Reconnect: the connection is gone; nothing more can be read in this cycle.
            for (std::size_t rest = index; rest < plan_.size(); ++rest) {
                emit_failure(plan_[rest], error);
            }
            client.close(); // normally closed by the client already; reopened next cycle
            report(ConnectionState::Disconnected, describe(error));
            result.outcome = CycleOutcome::ConnectionLost;
            return result;
        }
        return result;
    }

    void emit_decoded(const DReadBlock& block)
    {
        const RegisterBlock data{.start = block.start, .words = words_};
        for (const std::size_t index : block.points) {
            const auto& planned = points_[index];
            const auto decoded = decode(planned.point, data);
            if (decoded.ok()) {
                emit(planned.item, decoded.value(), domain::DataQuality::Good, std::nullopt, "");
            } else {
                emit(planned.item, std::nullopt, domain::DataQuality::Bad, std::nullopt,
                     decode_diagnostic(decoded.error()));
            }
        }
    }

    void emit_failure(const DReadBlock& block, const SlmpError& error)
    {
        // Only a PLC-reported failure has a native status: the raw 16-bit end code.
        const auto native = error.kind == SlmpErrorKind::EndCode && error.end_code
                                ? std::optional<acquisition::NativeStatusCode>{*error.end_code}
                                : std::nullopt;
        const std::string text = diagnostic(error);
        for (const std::size_t index : block.points) {
            emit(points_[index].item, std::nullopt, domain::DataQuality::Bad, native, text);
        }
    }

    void emit(acquisition::ItemId item, std::optional<domain::TelemetryValue> value,
              domain::DataQuality quality, std::optional<acquisition::NativeStatusCode> native,
              std::string diagnostic_text)
    {
        callbacks_.on_update(Update{.source_id = source_id_,
                                    .item_id = item,
                                    .value = std::move(value),
                                    .quality = quality,
                                    .source_timestamp = std::nullopt, // SLMP reads have none
                                    .native_status = native,
                                    .diagnostic = std::move(diagnostic_text)});
    }

    // Reports state transitions only.
    void report(ConnectionState state, std::string detail)
    {
        if (state_ == state) {
            return;
        }
        state_ = state;
        callbacks_.on_status(acquisition::Status{
            .source_id = source_id_, .state = state, .detail = std::move(detail)});
    }

    // Waits for the next cycle: on the poll grid, or after the backoff delay once enough
    // consecutive cycles failed.
    bool wait_next_cycle(unsigned failed_cycles, const std::stop_token& stop)
    {
        const auto now = clock_->now();
        const auto delay = next_poll_delay(poll_interval_, failed_cycles, options_.retry);
        if (delay <= poll_interval_) {
            grid_ = detail::next_poll_deadline(grid_, now, poll_interval_);
        } else {
            grid_ = now + jittered(delay);
        }
        return clock_->wait_until(grid_, stop);
    }

    std::chrono::milliseconds jittered(std::chrono::milliseconds delay)
    {
        if (options_.backoff_jitter <= 0.0) {
            return delay;
        }
        std::uniform_real_distribution<double> factor(1.0 - options_.backoff_jitter, 1.0);
        const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::duration<double, std::milli>(static_cast<double>(delay.count()) *
                                                      factor(rng_)));
        return std::max(value, poll_interval_); // backoff never polls faster than normal
    }

    const std::string source_id_;
    const std::chrono::milliseconds poll_interval_;
    const SlmpClientFactory factory_;
    const SlmpSourceOptions options_;
    const std::shared_ptr<ISlmpSourceClock> clock_;
    const std::vector<PlannedPoint> points_;
    const std::vector<DReadBlock> plan_;
    const acquisition::Callbacks callbacks_;
    std::mt19937_64 rng_;
    std::vector<std::uint16_t> words_;
    std::optional<ConnectionState> state_;
    ISlmpSourceClock::time_point grid_;
};

// ---- MitsubishiSlmpSource ----------------------------------------------------------------------

MitsubishiSlmpSource::MitsubishiSlmpSource(const SlmpSourceConfig& config,
                                           SlmpSourceOptions options)
    : MitsubishiSlmpSource(
          config,
          [client_options = config.client]() -> std::unique_ptr<ISlmpClient> {
              return std::make_unique<SlmpTcpClient>(client_options);
          },
          std::move(options))
{}

MitsubishiSlmpSource::MitsubishiSlmpSource(SlmpSourceConfig config, SlmpClientFactory factory,
                                           SlmpSourceOptions options,
                                           std::shared_ptr<ISlmpSourceClock> clock)
    : config_(std::move(config)), factory_(std::move(factory)), options_(std::move(options)),
      clock_(std::move(clock))
{
    validate_construction(config_, options_);
    if (!factory_ || !clock_) {
        throw std::invalid_argument("MitsubishiSlmpSource needs a client factory and a clock");
    }
}

MitsubishiSlmpSource::~MitsubishiSlmpSource()
{
    stop();
}

const std::string& MitsubishiSlmpSource::id() const noexcept
{
    return config_.source_id;
}

void MitsubishiSlmpSource::start(std::vector<acquisition::Item> items,
                                 acquisition::Callbacks callbacks)
{
    const std::lock_guard lock(lifecycle_mutex_);
    if (phase_ != Phase::Idle) {
        throw std::logic_error("MitsubishiSlmpSource::start() called after start() or stop()");
    }
    if (!callbacks.on_update || !callbacks.on_status) {
        throw std::invalid_argument("MitsubishiSlmpSource requires both callbacks");
    }
    if (items.empty()) {
        throw std::invalid_argument("MitsubishiSlmpSource requires at least one item");
    }
    std::map<std::string, std::size_t, std::less<>> by_locator;
    for (std::size_t index = 0; index < config_.points.size(); ++index) {
        by_locator.emplace(config_.points[index].locator, index);
    }
    std::unordered_set<acquisition::ItemId> ids;
    std::unordered_set<std::size_t> used_points;
    std::vector<PlannedPoint> planned;
    planned.reserve(items.size());
    for (const auto& item : items) {
        const auto found = by_locator.find(item.locator);
        if (found == by_locator.end()) {
            throw std::invalid_argument(
                std::format("MitsubishiSlmpSource '{}' has no point with locator '{}'",
                            config_.source_id, item.locator));
        }
        if (!ids.insert(item.id).second || !used_points.insert(found->second).second) {
            throw std::invalid_argument(
                "MitsubishiSlmpSource received a duplicate item ID or locator");
        }
        planned.push_back(
            PlannedPoint{.item = item.id, .point = config_.points[found->second].point});
    }
    // Published before the thread starts, so the worker thread observes it.
    worker_ = std::make_unique<Worker>(config_, factory_, options_, clock_, std::move(planned),
                                       std::move(callbacks));
    try {
        // The thread ID is published by the worker before its first callback, so stop() can
        // recognise a call from a callback without touching thread_ (assigned concurrently).
        thread_ = std::thread(
            [raw = worker_.get(), stop = stop_source_.get_token(), id = &worker_thread_] {
                id->store(std::this_thread::get_id());
                raw->run(stop);
            });
    } catch (...) {
        phase_ = Phase::Stopped; // nothing runs; the single start is consumed
        throw;
    }
    phase_ = Phase::Started;
}

void MitsubishiSlmpSource::stop() noexcept
{
    try {
        if (std::this_thread::get_id() == worker_thread_.load()) {
            // Precondition violation (called from a callback): joining would self-deadlock.
            // Only request the stop; the owner's stop() or the destructor joins.
            stop_source_.request_stop();
            return;
        }
        const std::lock_guard lock(lifecycle_mutex_);
        phase_ = Phase::Stopped;
        stop_source_.request_stop(); // ends waits at once; a request in progress completes first
        if (thread_.joinable()) {
            thread_.join();                          // after this no callback can run
            worker_thread_.store(std::thread::id{}); // the ID may be reused by another thread
        }
    } catch (...) {
        std::terminate(); // only reachable if locking or joining fails
    }
}

} // namespace ieg::slmp
