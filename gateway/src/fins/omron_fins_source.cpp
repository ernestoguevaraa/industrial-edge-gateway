#include "ieg/fins/omron_fins_source.hpp"

#include "fins/dm_read_plan.hpp"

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

namespace ieg::fins {
namespace {

using acquisition::ConnectionState;
using acquisition::Update;
using detail::DmReadBlock;
using detail::PlannedDmPoint;

void append_invalid_argument(std::string& errors, const auto& check)
{
    try {
        check();
    } catch (const std::invalid_argument& error) {
        errors += "\n - ";
        errors += error.what();
    }
}

void validate_points(const FinsSourceConfig& config, std::string& errors)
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

void validate_construction(const FinsSourceConfig& config, const FinsSourceOptions& options)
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
        throw std::invalid_argument("invalid OmronFinsSource configuration:" + errors);
    }
}

std::string describe(const FinsError& error)
{
    return std::format("{}: {}", diagnostic(error), error.detail);
}

} // namespace

SteadyFinsSourceClock::time_point SteadyFinsSourceClock::now()
{
    return std::chrono::steady_clock::now();
}

bool SteadyFinsSourceClock::wait_until(time_point deadline, const std::stop_token& stop)
{
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    // Returns early (and only) when stop is requested; the predicate never becomes true.
    static_cast<void>(wake.wait_until(lock, stop, deadline, [] { return false; }));
    return !stop.stop_requested();
}

// ---- Worker: everything that runs on the owner thread --------------------------------------

class OmronFinsSource::Worker
{
public:
    Worker(const FinsSourceConfig& config, FinsClientFactory factory,
           const FinsSourceOptions& options, std::shared_ptr<IFinsSourceClock> clock,
           std::vector<PlannedDmPoint> points, acquisition::Callbacks callbacks)
        : source_id_(config.source_id), poll_interval_(config.poll_interval),
          factory_(std::move(factory)), options_(options), clock_(std::move(clock)),
          points_(std::move(points)),
          plan_(detail::plan_dm_reads(
              points_, {.max_words_per_read = config.client.limits.max_words_per_read,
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
        Completed,     // every block was attempted
        Unreachable,   // a timeout or send failure ended the cycle
        SocketFailure, // a socket failure ended the cycle; the client must be reopened
        Stopped,
    };

    struct CycleResult
    {
        CycleOutcome outcome{CycleOutcome::Completed};
        bool any_success{false};
        // The PLC answered at least one request (success, end code or malformed response).
        bool any_answer{false};
    };

    void run_loop(const std::stop_token& stop)
    {
        std::unique_ptr<IFinsClient> client;
        unsigned failed_cycles = 0;
        unsigned unanswered_cycles = 0;
        grid_ = clock_->now();
        while (!stop.stop_requested()) {
            bool failed = true;
            if (client && client->is_open() && reopen_due(unanswered_cycles)) {
                // The PLC has not answered for a while: open a new socket, which resolves the
                // host name again, in case the PLC now has another address behind that name.
                client->close();
            }
            if (prepare_client(client)) {
                const auto result = run_cycle(*client, stop);
                if (result.outcome == CycleOutcome::Stopped) {
                    break;
                }
                if (result.outcome == CycleOutcome::SocketFailure) {
                    client->close(); // reopened (Connecting) before the next cycle
                }
                failed = !result.any_success;
                if (result.any_answer) {
                    unanswered_cycles = 0;
                } else if (result.outcome == CycleOutcome::Unreachable) {
                    ++unanswered_cycles;
                }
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

    // True when enough consecutive cycles ended without any answer from the PLC that the client
    // is reopened before the next one (FinsSourceOptions::reopen_after_unanswered_cycles).
    [[nodiscard]] bool reopen_due(unsigned unanswered_cycles) const noexcept
    {
        const auto threshold = options_.reopen_after_unanswered_cycles;
        return threshold > 0 && unanswered_cycles >= threshold;
    }

    // Creates the client if needed and opens it if it is closed.
    bool prepare_client(std::unique_ptr<IFinsClient>& client)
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

    CycleResult run_cycle(IFinsClient& client, const std::stop_token& stop)
    {
        CycleResult result;
        const RetryWait wait = [this, &stop](std::chrono::milliseconds delay) {
            if (delay <= std::chrono::milliseconds::zero()) {
                return !stop.stop_requested();
            }
            return clock_->wait_until(clock_->now() + delay, stop);
        };
        for (std::size_t index = 0; index < plan_.size(); ++index) {
            if (stop.stop_requested()) {
                result.outcome = CycleOutcome::Stopped;
                return result;
            }
            const auto& block = plan_[index];
            words_.assign(block.count, 0);
            const auto read =
                read_dm_words_with_retry(client, block.start, words_, options_.retry, wait);
            if (read.stopped) {
                result.outcome = CycleOutcome::Stopped;
                return result;
            }
            if (read.result.ok()) {
                result.any_success = true;
                result.any_answer = true;
                report(ConnectionState::Connected, "");
                emit_decoded(block);
                continue;
            }
            const FinsError& error = read.result.error();
            const auto failure = classify_failure(error, options_.retry).failure_class;
            if (failure == FailureClass::PlcReported || failure == FailureClass::Protocol) {
                result.any_answer = true;
                report(ConnectionState::Connected, ""); // the PLC did answer
                emit_failure(block, error);
                continue;
            }
            if (failure == FailureClass::Request) {
                emit_failure(block, error);
                continue;
            }
            // NoResponse, Transport or Socket: nothing more can be read in this cycle.
            for (std::size_t rest = index; rest < plan_.size(); ++rest) {
                emit_failure(plan_[rest], error);
            }
            report(ConnectionState::Disconnected, describe(error));
            result.outcome = failure == FailureClass::Socket ? CycleOutcome::SocketFailure
                                                             : CycleOutcome::Unreachable;
            return result;
        }
        return result;
    }

    void emit_decoded(const DmReadBlock& block)
    {
        const DmBlock data{.start = block.start, .words = words_};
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

    void emit_failure(const DmReadBlock& block, const FinsError& error)
    {
        // Only a PLC-reported failure has a native status: the raw 16-bit end code.
        const auto native = error.kind == FinsErrorKind::EndCode && error.end_code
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
                                    .source_timestamp = std::nullopt, // FINS DM reads have none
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
    const FinsClientFactory factory_;
    const FinsSourceOptions options_;
    const std::shared_ptr<IFinsSourceClock> clock_;
    const std::vector<PlannedDmPoint> points_;
    const std::vector<DmReadBlock> plan_;
    const acquisition::Callbacks callbacks_;
    std::mt19937_64 rng_;
    std::vector<std::uint16_t> words_;
    std::optional<ConnectionState> state_;
    IFinsSourceClock::time_point grid_;
};

// ---- OmronFinsSource ---------------------------------------------------------------------------

OmronFinsSource::OmronFinsSource(const FinsSourceConfig& config, FinsSourceOptions options)
    : OmronFinsSource(
          config,
          [client_options = config.client]() -> std::unique_ptr<IFinsClient> {
              return std::make_unique<FinsUdpClient>(client_options);
          },
          std::move(options))
{}

OmronFinsSource::OmronFinsSource(FinsSourceConfig config, FinsClientFactory factory,
                                 FinsSourceOptions options, std::shared_ptr<IFinsSourceClock> clock)
    : config_(std::move(config)), factory_(std::move(factory)), options_(std::move(options)),
      clock_(std::move(clock))
{
    validate_construction(config_, options_);
    if (!factory_ || !clock_) {
        throw std::invalid_argument("OmronFinsSource needs a client factory and a clock");
    }
}

OmronFinsSource::~OmronFinsSource()
{
    stop();
}

const std::string& OmronFinsSource::id() const noexcept
{
    return config_.source_id;
}

void OmronFinsSource::start(std::vector<acquisition::Item> items, acquisition::Callbacks callbacks)
{
    const std::lock_guard lock(lifecycle_mutex_);
    if (phase_ != Phase::Idle) {
        throw std::logic_error("OmronFinsSource::start() called after start() or stop()");
    }
    if (!callbacks.on_update || !callbacks.on_status) {
        throw std::invalid_argument("OmronFinsSource requires both callbacks");
    }
    if (items.empty()) {
        throw std::invalid_argument("OmronFinsSource requires at least one item");
    }
    std::map<std::string, std::size_t, std::less<>> by_locator;
    for (std::size_t index = 0; index < config_.points.size(); ++index) {
        by_locator.emplace(config_.points[index].locator, index);
    }
    std::unordered_set<acquisition::ItemId> ids;
    std::unordered_set<std::size_t> used_points;
    std::vector<PlannedDmPoint> planned;
    planned.reserve(items.size());
    for (const auto& item : items) {
        const auto found = by_locator.find(item.locator);
        if (found == by_locator.end()) {
            throw std::invalid_argument(
                std::format("OmronFinsSource '{}' has no point with locator '{}'",
                            config_.source_id, item.locator));
        }
        if (!ids.insert(item.id).second || !used_points.insert(found->second).second) {
            throw std::invalid_argument("OmronFinsSource received a duplicate item ID or locator");
        }
        planned.push_back(
            PlannedDmPoint{.item = item.id, .point = config_.points[found->second].point});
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

void OmronFinsSource::stop() noexcept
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

} // namespace ieg::fins
