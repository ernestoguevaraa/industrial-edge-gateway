#include "runtime/store_forward_consumer.hpp"

#include "common/backoff.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

// Store-and-forward consumer (docs/MVP3_STORE_AND_FORWARD_DESIGN.md §5–7). Invariant outside
// MemoryOnly (strict FIFO): every stored message is older than every pending message, which is
// older than every point still in the queue. StoreAndForward is left only when the store is
// empty; Direct then publishes pending messages before taking new points.

namespace ieg::runtime::detail {
namespace {

using output::PublishResult;
using output::PublishStatus;
using output::RetryDisposition;

// How long one wait for new points lasts before connectivity and shutdown are checked again.
constexpr auto kPopWait = std::chrono::milliseconds{200};

template <typename Duration>
long long milliseconds(Duration duration) noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

} // namespace

std::string_view to_string(ConsumerMode mode) noexcept
{
    switch (mode) {
    case ConsumerMode::Direct:
        return "direct";
    case ConsumerMode::StoreAndForward:
        return "store_forward";
    case ConsumerMode::Paused:
        return "paused";
    case ConsumerMode::MemoryOnly:
        return "memory_only";
    }
    return "unknown";
}

StoreForwardConsumer::StoreForwardConsumer(ConsumerContext context) : context_(std::move(context))
{}

void StoreForwardConsumer::run()
{
    refresh_backlog();
    if (mode_ != ConsumerMode::MemoryOnly) {
        if (backlog_ > 0) {
            enter_store_forward("backlog_at_startup", nullptr);
        } else {
            publish_mode();
        }
    }
    while (true) {
        const ConsumerSignals signals = context_.signals();
        if (signals.connections != connections_seen_) {
            // A new connection: the next attempt is not delayed by earlier failures.
            connections_seen_ = signals.connections;
            retry_failures_ = 0;
            if (!paused_) {
                retry_at_ = Clock::time_point{};
            }
        }
        if (signals.draining) {
            finish(signals);
            return;
        }
        switch (mode_) {
        case ConsumerMode::Direct:
            direct_step(signals);
            break;
        case ConsumerMode::StoreAndForward:
        case ConsumerMode::Paused:
            store_forward_step(signals);
            break;
        case ConsumerMode::MemoryOnly:
            memory_only_step(signals);
            break;
        }
    }
}

// ---- Modes --------------------------------------------------------------------------------------

void StoreForwardConsumer::direct_step(const ConsumerSignals& signals)
{
    if (pending_.empty()) {
        take_one(kPopWait);
        if (pending_.empty()) {
            return;
        }
    }
    // The wait for a point may have outlasted the snapshot.
    if (!signals.connected || !context_.signals().connected) {
        enter_store_forward("disconnected", nullptr);
        return;
    }
    publish_live_head();
}

void StoreForwardConsumer::store_forward_step(const ConsumerSignals& signals)
{
    if (paused_ && backlog_ == 0 && pending_.empty()) {
        // The probed message was deleted (max_attempts, InvalidPoint): nothing is left to hold
        // back, so the pause ends instead of delaying the next live point.
        resume();
        retry_at_ = Clock::time_point{};
    }
    const auto now = Clock::now();
    const bool ready = signals.connected && now >= retry_at_;
    if (ready && backlog_ == 0 && !paused_) {
        exit_store_forward();
        return;
    }
    const bool replay_now = ready && backlog_ > 0;
    collect(replay_now ? std::chrono::milliseconds::zero() : wait_budget(now));
    if (spill_due(Clock::now())) {
        spill();
        return; // re-evaluate: the spill may have failed (MemoryOnly) or shutdown may have begun
    }
    if (replay_now) {
        replay();
    }
}

void StoreForwardConsumer::memory_only_step(const ConsumerSignals& signals)
{
    const auto now = Clock::now();
    if (now >= store_retry_at_ && try_store_recovery()) {
        return;
    }
    const auto until_retry = std::max(
        std::chrono::duration_cast<std::chrono::milliseconds>(store_retry_at_ - Clock::now()),
        std::chrono::milliseconds{1});
    if (!signals.connected) {
        // MVP 2 behavior: do not take points while disconnected; the queue buffers them.
        context_.wait_for_connection(std::min(kPopWait, until_retry));
        return;
    }
    if (pending_.empty()) {
        take_one(std::min(kPopWait, until_retry));
        if (pending_.empty()) {
            return;
        }
    }
    // One attempt per point, as without a store.
    const auto& head = pending_.front();
    const auto [result, decision] = publish_once(head.message.destination, head.message.payload);
    if (decision.verdict == Verdict::Stop) {
        return; // shutdown: finish() handles the point
    }
    if (decision.verdict == Verdict::Delivered) {
        note_delivered();
    } else {
        count_drop(result);
        log_failure(result, "live", "dropped", head.attempts);
    }
    pending_.pop_front();
}

// A live point dropped after one failed attempt: permanent_dropped, or memory_only_dropped for a
// retryable failure (lost only because the store is unavailable).
void StoreForwardConsumer::count_drop(const Attempt& attempt)
{
    bump(attempt.result.retry == RetryDisposition::Permanent
             ? context_.counters.permanent_dropped
             : context_.counters.memory_only_dropped);
}

void StoreForwardConsumer::finish(const ConsumerSignals& signals)
{
    switch (mode_) {
    case ConsumerMode::Direct:
    case ConsumerMode::MemoryOnly:
        // Not after a Stopped result: the drain deadline has passed and the publisher is stopped.
        if (signals.connected && !publisher_stopped_) {
            publish_remaining_live(mode_ == ConsumerMode::MemoryOnly);
        }
        break;
    case ConsumerMode::StoreAndForward:
    case ConsumerMode::Paused:
        // The backlog is durable and strict FIFO forbids publishing newer points before it:
        // store what is left and exit without replaying.
        break;
    }
    persist_remaining();
}

// ---- Live points -------------------------------------------------------------------------------

bool StoreForwardConsumer::take_one(std::chrono::milliseconds timeout)
{
    auto point = context_.queue.pop_for(timeout);
    if (!point) {
        return false;
    }
    auto encoded = context_.publisher.encode(*point);
    if (!encoded.ok()) {
        bump(context_.counters.invalid_point);
        bump(context_.counters.permanent_dropped);
        log_failure(Attempt{.result = PublishResult::of(PublishStatus::InvalidPoint,
                                                        std::move(encoded.error)),
                            .threw = false},
                    "live", "dropped", 0);
        return true;
    }
    if (pending_.empty()) {
        pending_since_ = Clock::now();
    }
    pending_.push_back(PendingMessage{
        .message = std::move(encoded.message),
        .created_at =
            std::chrono::time_point_cast<std::chrono::milliseconds>(point->edge_timestamp),
        .attempts = 0});
    return true;
}

void StoreForwardConsumer::collect(std::chrono::milliseconds timeout)
{
    const std::size_t limit = context_.options.spill_batch;
    if (pending_.size() >= limit || !take_one(timeout)) {
        return;
    }
    while (pending_.size() < limit && take_one(std::chrono::milliseconds::zero())) {
    }
}

void StoreForwardConsumer::publish_live_head()
{
    auto& head = pending_.front();
    const auto [result, decision] = publish_once(head.message.destination, head.message.payload);
    switch (decision.verdict) {
    case Verdict::Delivered:
        note_delivered();
        pending_.pop_front();
        return;
    case Verdict::Drop:
        bump(context_.counters.permanent_dropped);
        log_failure(result, "live", "dropped", head.attempts);
        pending_.pop_front();
        return;
    case Verdict::Pause:
        // Kept at the head of pending; store_forward_step() writes it to the store.
        enter_store_forward("publish_failed", &result.result);
        pause(result.result);
        return;
    case Verdict::Stop:
        // Only after the drain deadline (finish() stores it); backing off also keeps a publisher
        // stopped by anyone else from being retried in a tight loop.
        enter_store_forward("publish_failed", &result.result);
        start_backoff();
        return;
    case Verdict::Retry:
        break;
    }
    if (decision.counts_as_attempt) {
        ++head.attempts;
        if (attempts_exhausted(head.attempts)) {
            log_failure(result, "live", "dropped", head.attempts);
            bump(context_.counters.permanent_dropped);
            context_.log.warn("event=message_dropped reason=max_attempts attempts={} "
                              "destination={}",
                              head.attempts, head.message.destination);
            pending_.pop_front();
            return;
        }
    }
    log_failure(result, "live", "retry", head.attempts);
    enter_store_forward("publish_failed", &result.result);
    start_backoff();
}

// Shutdown while connected: publish the remaining points as without a store, within the drain
// deadline (the runtime then stops the publisher, and a blocked publish returns Stopped). In
// Direct mode the first point that is not delivered ends it, and persist_remaining() stores it
// with everything after it; MemoryOnly keeps the MVP 2 rule of one attempt per point.
void StoreForwardConsumer::publish_remaining_live(bool memory_only)
{
    while (context_.signals().connected) {
        if (pending_.empty()) {
            if (!take_one(std::chrono::milliseconds::zero())) {
                return; // the queue is closed and drained
            }
            continue; // an unencodable point was dropped, or pending_ has the new one
        }
        auto& head = pending_.front();
        const auto [result, decision] =
            publish_once(head.message.destination, head.message.payload);
        if (decision.verdict == Verdict::Delivered) {
            note_delivered();
            pending_.pop_front();
            continue;
        }
        if (decision.verdict == Verdict::Stop) {
            return;
        }
        if (decision.verdict == Verdict::Drop || memory_only) {
            count_drop(result);
            log_failure(result, "live", "dropped", head.attempts);
            pending_.pop_front();
            continue;
        }
        if (decision.counts_as_attempt) {
            ++head.attempts;
        }
        log_failure(result, "live", "retry", head.attempts);
        return;
    }
}

// Writes pending_ and everything still queued to the store; what cannot be written is counted in
// shutdown_dropped.
void StoreForwardConsumer::persist_remaining()
{
    // Best effort: acknowledges that failed earlier (otherwise the next run republishes them).
    if (!unacknowledged_.empty() &&
        store_call("acknowledge", [&] { context_.store.acknowledge(unacknowledged_); })) {
        unacknowledged_.clear();
    }
    // Everything left goes to the store in one transaction (one fsync after the drain deadline),
    // bounded by queue_capacity points plus what was already pending.
    while (take_one(std::chrono::milliseconds::zero())) {
    }
    if (!pending_.empty()) {
        spill();
    }
    std::uint64_t lost = pending_.size();
    pending_.clear();
    while (context_.queue.pop_for(std::chrono::milliseconds::zero())) {
        ++lost;
    }
    if (lost > 0) {
        bump(context_.counters.shutdown_dropped, lost);
        context_.log.warn("event=shutdown_not_stored points={} reason=\"message store "
                          "unavailable\"",
                          lost);
    }
}

// ---- Store --------------------------------------------------------------------------------------

bool StoreForwardConsumer::spill_due(Clock::time_point now) const
{
    return !pending_.empty() && (pending_.size() >= context_.options.spill_batch ||
                                 now - pending_since_ >= context_.options.spill_interval);
}

bool StoreForwardConsumer::spill()
{
    std::vector<persistence::NewMessage> batch;
    batch.reserve(pending_.size());
    for (const auto& pending : pending_) {
        batch.push_back(persistence::NewMessage{.topic = pending.message.destination,
                                                .payload = pending.message.payload,
                                                .created_at = pending.created_at});
    }
    std::vector<persistence::EnqueueResult> results;
    if (!store_call("enqueue", [&] { results = context_.store.enqueue_batch(batch); })) {
        return false; // nothing was written; pending_ is kept
    }
    note_store_write();
    std::vector<persistence::MessageId> attempted;
    std::size_t evicted = 0;
    std::size_t rejected = 0;
    for (std::size_t i = 0; i < results.size(); ++i) {
        const auto& result = results[i];
        evicted += result.evicted;
        if (!result.stored()) {
            ++rejected;
            continue;
        }
        // One id per failed attempt: record_attempt() increments once per occurrence.
        for (std::int64_t n = 0; n < pending_[i].attempts; ++n) {
            attempted.push_back(result.id);
        }
    }
    pending_.clear();
    if (evicted > 0 && !episode_evictions_logged_) {
        episode_evictions_logged_ = true;
        context_.log.warn("event=store_full policy=drop_oldest evicted={} note=\"the oldest stored "
                          "messages are being dropped; further evictions are summarized\"",
                          evicted);
    }
    if (rejected > 0 && !episode_rejections_logged_) {
        episode_rejections_logged_ = true;
        context_.log.warn("event=store_rejected messages={} note=\"the store refused new messages "
                          "(reject_new while full, or larger than max_bytes); further rejections "
                          "are summarized\"",
                          rejected);
    }
    // The messages are stored either way, so this returns true; a failure here still switches to
    // MemoryOnly and is seen by try_store_recovery() as a failed probe.
    if (!attempted.empty() &&
        store_call("record_attempt", [&] { context_.store.record_attempt(attempted); })) {
        note_store_write();
    }
    refresh_backlog();
    return true;
}

void StoreForwardConsumer::replay()
{
    std::vector<persistence::StoredMessage> batch;
    // While paused, only the head is tried again (a probe).
    const std::size_t limit = paused_ ? 1 : context_.options.replay_batch;
    if (!store_call("peek", [&] { batch = context_.store.peek(limit); })) {
        return;
    }
    std::vector<persistence::MessageId> done; // delivered or dropped: deleted together
    std::vector<persistence::MessageId> attempted;
    for (const auto& message : batch) {
        const ConsumerSignals signals = context_.signals();
        if (!signals.connected || signals.draining || spill_due(Clock::now())) {
            break;
        }
        const auto [result, decision] = publish_once(message.topic, message.payload);
        if (decision.verdict == Verdict::Delivered) {
            done.push_back(message.id);
            bump(context_.counters.replayed);
            ++episode_replayed_;
            note_delivered();
            if (paused_) {
                resume();
            }
            continue;
        }
        if (decision.verdict == Verdict::Drop) {
            done.push_back(message.id);
            bump(context_.counters.permanent_dropped);
            log_failure(result, "store", "dropped", message.attempts);
            continue;
        }
        if (decision.verdict == Verdict::Pause) {
            pause(result.result);
            break;
        }
        if (decision.verdict == Verdict::Stop) {
            start_backoff();
            break;
        }
        // Retry: the message stays at the head of the store.
        const std::int64_t attempts = message.attempts + (decision.counts_as_attempt ? 1 : 0);
        if (decision.counts_as_attempt && attempts_exhausted(attempts)) {
            done.push_back(message.id);
            bump(context_.counters.permanent_dropped);
            log_failure(result, "store", "dropped", attempts);
            context_.log.warn("event=message_dropped reason=max_attempts attempts={} id={} "
                              "destination={}",
                              attempts, message.id, message.topic);
            break; // the next message gets a fresh attempt in the next step
        }
        if (decision.counts_as_attempt) {
            attempted.push_back(message.id);
        }
        log_failure(result, "store", "retry", attempts);
        start_backoff();
        break;
    }
    acknowledge_and_record(done, attempted);
}

bool StoreForwardConsumer::acknowledge_and_record(
    const std::vector<persistence::MessageId>& done,
    const std::vector<persistence::MessageId>& attempted)
{
    // Acknowledged only after Delivered (or a deliberate drop). If this fails, the ids are kept and
    // acknowledged first when the store recovers; only a crash before that republishes them
    // (duplicates, never a loss).
    if (!done.empty()) {
        if (!store_call("acknowledge", [&] { context_.store.acknowledge(done); })) {
            unacknowledged_.insert(unacknowledged_.end(), done.begin(), done.end());
            return false;
        }
        note_store_write();
    }
    if (!attempted.empty()) {
        // On failure the attempts are not recorded: max_attempts then counts fewer attempts.
        if (!store_call("record_attempt", [&] { context_.store.record_attempt(attempted); })) {
            return false;
        }
        note_store_write();
    }
    refresh_backlog();
    return true;
}

void StoreForwardConsumer::refresh_backlog()
{
    persistence::StoreStats stats;
    if (!store_call("stats", [&] { stats = context_.store.stats(); })) {
        return;
    }
    backlog_ = stats.messages;
    auto& counters = context_.counters;
    counters.backlog_messages.store(stats.messages, std::memory_order_relaxed);
    counters.backlog_bytes.store(stats.bytes, std::memory_order_relaxed);
    counters.stored.store(stats.enqueued, std::memory_order_relaxed);
    counters.store_evicted.store(stats.evicted, std::memory_order_relaxed);
    counters.store_rejected.store(stats.rejected, std::memory_order_relaxed);
}

bool StoreForwardConsumer::try_store_recovery()
{
    // The probe writes whenever there is something to write: first the acknowledges that failed
    // (nothing is replayed before they succeed), then the pending points. Only with nothing to
    // write is a read the probe; it does not reset the store backoff (note_store_write() does),
    // so a store that can be read but not written keeps backing off. Any store error during the
    // probe (including record_attempt inside spill()) means "not recovered".
    const auto failures_before = failed_store_operations_;
    bool wrote = false;
    if (!unacknowledged_.empty()) {
        if (!store_call("acknowledge", [&] { context_.store.acknowledge(unacknowledged_); })) {
            return false;
        }
        unacknowledged_.clear();
        note_store_write();
        wrote = true;
    }
    if (!pending_.empty()) {
        spill();
        wrote = true;
    } else if (!wrote) {
        store_call("peek", [&] { static_cast<void>(context_.store.peek(1)); });
    }
    if (failed_store_operations_ != failures_before) {
        return false;
    }
    refresh_backlog();
    if (failed_store_operations_ != failures_before) {
        return false; // refresh_backlog() itself failed
    }
    context_.log.info("event=store_recovered failed_operations={} backlog_messages={} probe={}",
                      failed_store_operations_, backlog_, wrote ? "write" : "read");
    failed_store_operations_ = 0;
    mode_ = ConsumerMode::Direct; // leaves MemoryOnly, so enter_store_forward() logs a new episode
    if (backlog_ > 0) {
        enter_store_forward("store_recovered", nullptr);
    } else {
        publish_mode();
    }
    return true;
}

void StoreForwardConsumer::note_store_write() noexcept
{
    store_failures_ = 0;
}

template <typename Operation>
bool StoreForwardConsumer::store_call(std::string_view operation, Operation&& operation_body)
{
    try {
        std::forward<Operation>(operation_body)();
        return true;
    } catch (const persistence::StoreError& error) {
        enter_memory_only(operation, persistence::to_string(error.kind()), error.native_code(),
                          error.what());
    } catch (const std::exception& error) {
        enter_memory_only(operation, "Internal", 0, error.what());
    }
    return false;
}

void StoreForwardConsumer::enter_memory_only(std::string_view operation, std::string_view kind,
                                             int native_code, std::string_view error)
{
    bump(context_.counters.store_errors);
    ++failed_store_operations_;
    const auto delay =
        ieg::detail::backoff_delay(store_failures_, context_.options.store_retry_initial_delay,
                                   context_.options.store_retry_max_delay);
    if (store_failures_ < 32) {
        ++store_failures_;
    }
    store_retry_at_ = Clock::now() + delay;
    if (mode_ == ConsumerMode::MemoryOnly) {
        context_.log.debug("event=store_retry_failed op={} kind={} native_code={} error=\"{}\" "
                           "retry_in_ms={}",
                           operation, kind, native_code, error, delay.count());
        return;
    }
    context_.log.error("event=store_error op={} kind={} native_code={} error=\"{}\" "
                       "action=\"memory-only until the store recovers; retry in {} ms\"",
                       operation, kind, native_code, error, delay.count());
    mode_ = ConsumerMode::MemoryOnly;
    paused_ = false;
    publish_mode();
}

// ---- Publishing ---------------------------------------------------------------------------------

StoreForwardConsumer::Attempt StoreForwardConsumer::attempt(std::string_view destination,
                                                            std::string_view payload)
{
    try {
        return Attempt{.result = context_.publisher.publish_encoded(destination, payload),
                       .threw = false};
    } catch (const std::exception& error) {
        bump(context_.counters.publish_errors);
        context_.log.error("event=publish_threw error=\"{}\"", error.what());
        return Attempt{.result = PublishResult::of(PublishStatus::Unavailable,
                                                   std::string{"publish threw: "} + error.what()),
                       .threw = true};
    }
}

StoreForwardConsumer::Outcome StoreForwardConsumer::publish_once(std::string_view destination,
                                                                 std::string_view payload)
{
    Outcome outcome{.attempt = attempt(destination, payload), .decision = {}};
    count(outcome.attempt);
    outcome.decision = decide(outcome.attempt);
    return outcome;
}

void StoreForwardConsumer::count(const Attempt& attempt)
{
    if (attempt.threw) {
        return; // counted in publish_errors
    }
    auto& counters = context_.counters;
    switch (attempt.result.status) {
    case PublishStatus::Delivered:
        bump(counters.delivered);
        return;
    case PublishStatus::NotConnected:
        bump(counters.not_connected);
        return;
    case PublishStatus::Unavailable:
        bump(counters.unavailable);
        return;
    case PublishStatus::Timeout:
        bump(counters.timeout);
        return;
    case PublishStatus::Rejected:
        bump(counters.rejected);
        return;
    case PublishStatus::InvalidPoint:
        bump(counters.invalid_point);
        return;
    case PublishStatus::Stopped:
        bump(counters.stopped_in_flight);
        return;
    }
}

StoreForwardConsumer::Decision StoreForwardConsumer::decide(const Attempt& attempt)
{
    const auto& result = attempt.result;
    if (attempt.threw) {
        return Decision{.verdict = Verdict::Retry, .counts_as_attempt = true};
    }
    if (result.status == PublishStatus::Delivered) {
        permanent_streak_ = 0;
        return Decision{.verdict = Verdict::Delivered, .counts_as_attempt = false};
    }
    if (result.status == PublishStatus::Stopped) {
        publisher_stopped_ = true;
        return Decision{.verdict = Verdict::Stop, .counts_as_attempt = false};
    }
    if (result.retry == RetryDisposition::Permanent) {
        // Only the broker's refusals count towards a pause; an InvalidPoint is about the message.
        const auto threshold = context_.options.permanent_pause_threshold;
        if (result.status == PublishStatus::Rejected && threshold > 0 &&
            ++permanent_streak_ >= threshold) {
            return Decision{.verdict = Verdict::Pause, .counts_as_attempt = false};
        }
        return Decision{.verdict = Verdict::Drop, .counts_as_attempt = false};
    }
    // Timeout and retryable rejections reached the broker (or may have); NotConnected and
    // Unavailable were definitely not submitted and say nothing about the message.
    const bool reached_broker =
        result.status == PublishStatus::Timeout || result.status == PublishStatus::Rejected;
    return Decision{.verdict = Verdict::Retry, .counts_as_attempt = reached_broker};
}

void StoreForwardConsumer::note_delivered()
{
    retry_failures_ = 0;
    if (failure_streak_ > 0) {
        context_.log.info("event=publish_recovered failed_points={}", failure_streak_);
        failure_streak_ = 0;
    }
}

// The first failure after a success is logged; the rest are summarized.
void StoreForwardConsumer::log_failure(const Attempt& attempt, std::string_view source,
                                       std::string_view action, std::int64_t attempts)
{
    if (failure_streak_++ > 0) {
        return;
    }
    context_.log.warn("event=publish_failed status={} retry={} detail=\"{}\" source={} action={} "
                      "attempts={} note=\"further failures are summarized\"",
                      output::to_string(attempt.result.status),
                      output::to_string(attempt.result.retry), attempt.result.detail, source,
                      action, attempts);
}

bool StoreForwardConsumer::attempts_exhausted(std::int64_t attempts) const noexcept
{
    return context_.options.max_attempts > 0 && attempts >= context_.options.max_attempts;
}

// ---- Transitions --------------------------------------------------------------------------------

void StoreForwardConsumer::enter_store_forward(std::string_view reason,
                                               const output::PublishResult* cause)
{
    if (mode_ == ConsumerMode::StoreAndForward || mode_ == ConsumerMode::Paused) {
        return;
    }
    mode_ = ConsumerMode::StoreAndForward;
    episode_start_ = Clock::now();
    episode_replayed_ = 0;
    episode_evictions_logged_ = false;
    episode_rejections_logged_ = false;
    publish_mode();
    context_.log.info("event=store_forward_enter reason={} status={} backlog_messages={} "
                      "backlog_bytes={}",
                      reason, cause != nullptr ? output::to_string(cause->status) : "none",
                      backlog_, context_.counters.backlog_bytes.load(std::memory_order_relaxed));
}

void StoreForwardConsumer::exit_store_forward()
{
    mode_ = ConsumerMode::Direct;
    publish_mode();
    context_.log.info("event=store_forward_exit replayed={} duration_ms={}", episode_replayed_,
                      milliseconds(Clock::now() - episode_start_));
}

void StoreForwardConsumer::pause(const output::PublishResult& cause)
{
    const auto delay = context_.options.retry_max_delay;
    if (!paused_) {
        paused_since_ = Clock::now();
    }
    paused_ = true;
    retry_at_ = Clock::now() + delay;
    publish_mode();
    context_.log.error("event=replay_paused reason=consecutive_permanent_rejections count={} "
                       "status={} detail=\"{}\" resume_in_ms={} note=\"no message is dropped "
                       "while paused\"",
                       permanent_streak_, output::to_string(cause.status), cause.detail,
                       delay.count());
}

void StoreForwardConsumer::resume()
{
    paused_ = false;
    permanent_streak_ = 0;
    publish_mode();
    context_.log.info("event=replay_resumed paused_ms={}",
                      milliseconds(Clock::now() - paused_since_));
}

void StoreForwardConsumer::start_backoff()
{
    // While paused, a probe that fails in a retryable way keeps the pause interval (D19); the
    // short backoff would otherwise turn the pause into a fast retry loop.
    const auto delay =
        paused_ ? context_.options.retry_max_delay
                : ieg::detail::backoff_delay(retry_failures_, context_.options.retry_initial_delay,
                                             context_.options.retry_max_delay);
    retry_at_ = Clock::now() + delay;
    if (retry_failures_ < 32) {
        ++retry_failures_;
    }
}

void StoreForwardConsumer::publish_mode()
{
    const ConsumerMode published =
        mode_ == ConsumerMode::StoreAndForward && paused_ ? ConsumerMode::Paused : mode_;
    context_.mode.store(published, std::memory_order_relaxed);
}

std::chrono::milliseconds StoreForwardConsumer::wait_budget(Clock::time_point now) const
{
    auto budget = std::chrono::duration_cast<std::chrono::milliseconds>(kPopWait);
    if (retry_at_ > now) {
        budget = std::min(budget, std::chrono::duration_cast<std::chrono::milliseconds>(
                                      retry_at_ - now + std::chrono::milliseconds{1}));
    }
    if (!pending_.empty()) {
        const auto due = pending_since_ + context_.options.spill_interval;
        budget = std::min(budget, due > now ? std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  due - now + std::chrono::milliseconds{1})
                                            : std::chrono::milliseconds::zero());
    }
    return budget;
}

} // namespace ieg::runtime::detail
