# MVP 3 — SQLite store-and-forward design

Status: Implemented (steps 1–7) and audited (3.2–3.6); part of the v0.3.0 release candidate,
not yet released. The sections below are the accepted design; where the implementation refines
it, see "Implementation notes (step 4)" and the "Done" notes in §12. Effective guarantees: §7.4;
residual risks: §7.5; measurements: [MVP3_PERFORMANCE.md](MVP3_PERFORMANCE.md).
User documentation: `docs/ARCHITECTURE.md` §2.8 and `docs/RUNBOOK.md` section 18.\
Related: [ADR-004](adr/004-publish-pre-encoded-messages.md) (publisher interface change).

Goal: when the MQTT broker is unreachable, or a publish fails in a retryable way, telemetry is
persisted locally and published later, oldest first, including across gateway restarts. With
persistence absent or disabled, the gateway behaves exactly as today.

## 1. Decisions for the reviewer

Each entry is a deviation from, or a judgment call inside, the prescribed design. The review
accepted all recommendations; D17–D19 record the answers to the former open questions Q1–Q3 and
amend D4, D8, D9 and D10 where noted.

### D1. Extend `ITelemetryPublisher` with `encode()` and `publish_encoded()`; keep `publish()`

- **Decision.** Add two pure virtual functions (see §4.1 and ADR-004). `publish(point)` stays and
  is specified as equivalent to `encode(point)` followed by `publish_encoded(...)`.
- **Alternatives.** (a) Make `publish()` non-virtual on top of the two new functions. (b) A
  separate `ITelemetryEncoder` next to a byte-level `IMessageSink`. (c) The runtime builds topic
  and JSON itself via `mqtt::detail`.
- **Reasoning.** Keeping `publish()` virtual leaves every existing mock expectation and test
  unchanged (needed for "identical when disabled"). One object owning both encoding and sending
  guarantees that the topic prefix used by `encode()` is the one the publisher was configured
  with. (c) would leak MQTT topic rules into the core (ADR-002).
- **Risk.** Source-incompatible for out-of-tree `ITelemetryPublisher` implementations (in-tree:
  `MqttPublisher` and `MockTelemetryPublisher` only). Two ways to publish must stay equivalent;
  a test pins `publish(p) == publish_encoded(encode(p))` (including InvalidPoint details).

### D2. Persistence disabled keeps today's consumer loop verbatim

- **Decision.** The runtime has two consumer loops: the existing MVP 2 loop, unchanged, used when
  no store is configured, and a new store-and-forward loop used only with a store.
- **Alternatives.** One generalized loop with "no store" branches.
- **Reasoning.** The prescribed requirement is *identical behavior, stats and logs* when disabled.
  Not touching that code path is the strongest guarantee, and the existing runtime tests remain
  the regression suite without modification. Shared pieces (result accounting, logging helpers)
  are factored out without changing their output.
- **Risk.** Two loops to maintain. Mitigated by shared helpers and by running the existing runtime
  tests unchanged in every step.

### D3. Introduce `persistence::IMessageStore`; `SqliteMessageStore` implements it

- **Decision.** Extract an SDK-neutral interface (enqueue, enqueue_batch, peek, acknowledge,
  record_attempt, size, stats) in `message_store.hpp`. The runtime depends on the interface.
- **Alternatives.** The runtime uses the concrete `SqliteMessageStore` only.
- **Reasoning.** Run-time store errors (Full, Io, Internal) cannot be produced reliably with a
  real SQLite file in CI. A fault-injecting wrapper around a real store makes §7.3 testable, and a
  recording wrapper proves that only the consumer thread touches the store.
- **Risk.** Small API addition; virtual-call overhead is negligible next to disk I/O.

### D4. The store is opened by the factory, before any thread starts

- **Decision.** `make_gateway_runtime()` opens the store (if enabled) and passes it to the
  `GatewayRuntime` constructor. Any `StoreError` or `std::invalid_argument` becomes
  `StartupError`, so `main()` logs `event=startup_validation_failed` and exits with code 2. No
  file is created when persistence is disabled.
- **Alternatives.** Open in `GatewayRuntime::start()` (exit code 1, `event=start_failed`).
- **Reasoning.** Prescribed (`StartupError`); the backlog size is known before `start()`, and a
  failure happens before any network activity or thread exists.
- **Risk.** Exit code 2 ("configuration error") also covers non-configuration causes (file locked
  by another instance, I/O error, corrupt file). The log line names the cause and the path.
  Amended by D18: a corrupt or foreign file is moved aside automatically instead of blocking
  startup.

### D5. Acknowledge replayed messages in batches

- **Decision.** In store-and-forward mode the consumer peeks up to `replay_batch` (default 100)
  messages, publishes them one by one, and acknowledges the delivered ones (and deletes the
  permanently failed ones) in one transaction when the batch ends, a retryable failure occurs,
  a spill is due, or shutdown begins. A message is acknowledged only after `Delivered`.
- **Alternatives.** One acknowledge transaction per message.
- **Reasoning.** With `sync: full` each transaction is an fsync; per-message acknowledges would cap
  the replay rate at the disk's fsync rate and wear flash storage.
- **Risk.** After a crash or power loss, up to `replay_batch` already delivered messages are
  published again (duplicates; allowed by at-least-once).

### D6. Spill the memory queue in time- and size-bounded batches

- **Decision.** In store-and-forward mode, points popped from the memory queue are encoded and
  collected in a consumer-local `pending` list, and written with one `enqueue_batch()` when it
  holds `spill_batch` (default 500) points, when the oldest has waited `spill_interval` (default
  1 s), before every replay batch that is due, and at shutdown.
- **Alternatives.** One transaction per pop; or no popping while disconnected (today), spilling
  only when the queue is nearly full.
- **Reasoning.** Bounds the fsync rate to about one per second during an outage while still
  moving data to disk promptly. Points in `pending` are in memory only, exactly like points in
  the queue, so a crash loses at most what the memory queue would have lost anyway.
- **Risk.** On a crash, up to `spill_interval` of popped points are lost (they were never
  durable). Tunable in `RuntimeOptions` (not YAML, see D13).

### D7. Shutdown: Direct mode publishes as today; store-and-forward mode persists and exits

- **Decision.** Within `drain_timeout`: in Direct mode (connected, empty store) the consumer keeps
  publishing the queue as today; whatever is left when the deadline interrupts it (the in-flight
  message whose publish returned `Stopped`, `pending`, the rest of the queue) is written to the
  store. In store-and-forward mode the consumer writes `pending` and the whole queue to the store
  and exits **without** replaying the backlog, even if connected. While disconnected it persists
  and exits immediately (no waiting, as today).
- **Alternatives.** Keep replaying the backlog until the deadline when connected.
- **Reasoning.** In store-and-forward mode strict FIFO forbids publishing queued points before the
  backlog, and the backlog is already durable. Replaying during shutdown shortens nothing that
  matters but makes an interrupted publish (duplicate on next start) likely and always uses the
  full `drain_timeout`.
- **Risk.** Writing the leftovers happens after the publisher is stopped, so shutdown can exceed
  `drain_timeout` by one store transaction (bounded by `queue_capacity` messages, normally
  milliseconds; unbounded only if the disk hangs). The Compose `stop_grace_period` (15 s) covers
  the default 3 s drain timeout plus this.

### D8. Retry policy and backoff are owned by the runtime

- **Decision.** Retryable outcomes: `NotConnected`, `Unavailable`, `Timeout`, `Rejected` with
  `Retryable`, `Stopped` (shutdown only), and `publish_encoded()` throwing (counted in
  `publish_errors`). The message stays in (or is written to) the store; `record_attempt()` is
  called when the attempt reached the broker or may have (D17). `NotConnected` waits for the next `Connected` status (reconnecting is the publisher's
  job). The others wait `backoff_delay(failures, retry_initial_delay = 500 ms,
  retry_max_delay = 30 s)` (`common/backoff.hpp`) while spilling continues. The failure counter
  resets on `Delivered` and on every new `Connected` transition.
- **Alternatives.** Immediate retry; reuse the MQTT reconnect delays from the publisher options.
- **Reasoning.** Prescribed. The runtime cannot see publisher options (they are adapter-specific),
  and the delays match the MQTT reconnect defaults.
- **Risk.** See D9 (head-of-line blocking) and D17 (attempt cap).

### D9. Head-of-line blocking by a message rejected as retryable (superseded by D17)

- **Original decision.** Retry indefinitely, oldest first. A message the broker keeps rejecting
  with a retryable reason (e.g. `0x80 Unspecified error`, or an unexpected reason code, which
  `map_puback_reason` maps to `Retryable`) would stop the replay behind it.
- **Review (Q1).** Add an attempt cap: see D17.

### D10. Permanent failures drop the message, including a whole backlog

- **Decision.** As prescribed: `InvalidPoint` (from `encode()` or `publish_encoded()`) and
  `Rejected` with `Permanent` drop the message (acknowledge it if it came from the store), count
  it in `permanent_dropped`, log it (first of a streak, the rest summarized) and never retry it.
- **Risk.** A broker misconfiguration that answers `0x87 Not authorized` for every message would
  delete the backlog message by message at full speed. Mitigated by D19 (the replay pauses after
  a run of permanent rejections).

### D11. Run-time store errors degrade to memory-only; the store is retried on the same handle

- **Decision.** Any `StoreError` during operation (Full, Io, Internal, and the unlikely Busy,
  Corrupt) is logged (`event=store_error`), counted, and switches the consumer to MemoryOnly
  mode: exactly the MVP 2 semantics (wait without popping while disconnected, one attempt per
  point while connected). Popped points that could not be written stay in `pending` and are
  handled first. The store is retried after `backoff_delay(n, 1 s, 60 s)`; on success
  `event=store_recovered` and the consumer returns to store-and-forward (or Direct if the store
  is empty).
- **Post-review amendment (validation of steps 1–7).** The retry probe writes whenever there is
  something to write: first the acknowledges that failed (their ids are kept in memory, and
  nothing is replayed before they succeed), then `pending`. Only with nothing to write is the
  probe a read (`probe=read` in `store_recovered`). The backoff counter `n` is reset only by a
  successful write, and any store error during the probe (including `record_attempt` after a
  successful enqueue) means "not recovered". Before this amendment a store that could be read but
  not written (disk full) passed the read probe, reset the backoff and republished the same
  replay batch about once per second, indefinitely.
- **Alternatives.** Reopen the database file on Io/Corrupt; or stop the gateway (exit) so that an
  orchestrator restarts it.
- **Reasoning.** Prescribed ("degrade, never crash or hang, retry later"). Reopening a file that
  just failed with I/O errors while holding an exclusive lock adds failure modes for little gain.
- **Risk.** While MemoryOnly and connected, live data may overtake the stored backlog (strict FIFO
  is not kept during a store failure). Live points dropped after a retryable failure in MemoryOnly
  are counted in `memory_only_dropped` (post-review amendment), so the summary can report them as
  losses without treating every retried publish as one. A write that fails with an I/O error
  (disk full or failing) leaves the handle usable once writes succeed again (verified in audit
  3.2, §7.4). After Corrupt the handle may stay unusable until a restart; the error is logged once
  per failure streak and counted in the summary.

### D12. Counter semantics

- **Decision.** New counters (§9) move only when persistence is enabled, so a disabled gateway
  reports the same stats as today. `delivered` counts every successful publish (live and replay);
  `replayed` is the subset that came from the store. The failure counters (`not_connected`,
  `unavailable`, `timeout`, `rejected`, `invalid_point`) count attempts, not messages.
  `stopped_in_flight` still counts the interrupted publish at shutdown even when that message is
  then stored; `shutdown_dropped` counts messages neither delivered nor saved at shutdown.
  `store_evicted` includes messages trimmed when the store was opened with lower limits.
- **Risk.** With persistence enabled, `failed` in the summary no longer means "lost"; the summary
  gets the explicit loss counters instead (§9).

### D13. Tuning knobs stay out of YAML

- **Decision.** YAML gets exactly the prescribed keys (§8). Batch sizes, spill interval and
  backoff delays are `RuntimeOptions` fields with defaults (§4.3); tests shorten them.
- **Alternatives.** Expose them under `persistence:`.
- **Risk.** Field deployments cannot tune them without a rebuild; they can be exposed later
  without breaking the schema.

### D14. Replay is byte-identical, so an old backlog keeps its old topic

- **Decision.** The stored destination and payload are published verbatim. If `mqtt.topic_prefix`
  changes between runs, or an upgrade changes the payload format, the backlog written before is
  still published with the old topic and format.
- **Reasoning.** Prescribed (byte-identical replay, never rebuild a `TelemetryPoint`).
- **Risk.** Consumers may see the old topic for the backlog after a prefix change. Documented in
  the runbook (step 7).

### D15. Store metadata and paths

- **Decision.** `created_at` of a stored message is the point's `edge_timestamp` (truncated to
  milliseconds), not the time of the write. A relative `persistence.path` is resolved against the
  process working directory (as SQLite does); the absolute path is logged at startup. The parent
  directory must exist (the store does not create it).
- **Alternatives.** Time of the write; resolving relative paths against the configuration file's
  directory.
- **Risk.** A relative path behaves differently when the working directory changes (systemd
  units, containers); the examples use absolute paths.

### D16. Live data waits behind the backlog; replay throughput is 1/RTT

- **Decision.** Strict FIFO (prescribed): while a backlog exists, new points are stored, not
  published, so their latency grows with the backlog. `publish_encoded()` is synchronous (one
  message in flight), as today, so replay runs at about one message per broker round trip.
- **Risk.** After a long outage on a high-rate gateway the backlog drains slowly, and if the data
  rate exceeds 1/RTT it never drains (true for Direct mode today as well). Pipelining several
  messages in flight is deferred to the benchmarks milestone.

### D17. Attempt cap (review answer to Q1)

- **Decision.** `StoreForwardOptions::max_attempts` (default 10; 0 = no cap). `record_attempt()` is
  called only for failed attempts that reached the broker or may have: `Timeout`, `Rejected` with
  `Retryable`, and `publish_encoded()` throwing. `NotConnected`, `Unavailable` and `Stopped`
  mean the message was definitely not submitted, so they say nothing about the message and are
  not recorded. When a recorded attempt brings a stored message's persisted `attempts` to
  `max_attempts`, the message is dropped like a permanent failure: acknowledged (deleted),
  counted in `permanent_dropped`, logged with `action=dropped reason=max_attempts attempts=N`.
- **Alternatives.** Count every retryable outcome (a long outage or a full in-flight window would
  then drop healthy messages); count only broker rejections (a message that makes the broker
  drop the connection, e.g. larger than its maximum packet size, shows up as `Timeout` and would
  block forever); an in-memory counter (reset by every restart).
- **Reasoning.** The persisted counter survives restarts, so a poison message cannot block the
  backlog forever through a restart loop. With the backoff of D8, 10 attempts take about two
  minutes, long enough to ride out short broker trouble.
- **Risk.** A broker that keeps timing out on every message while staying connected (e.g.
  overloaded for minutes) can exhaust the cap of the head messages and drop them. The cap and the
  backoff are `RuntimeOptions` (D13); the drops are visible in `permanent_dropped` and the log.
- This narrows the prescribed "retryable: call `record_attempt`" to attempts that reached the
  broker or may have.

### D18. Quarantine of an unusable store file (review answer to Q2)

- **Decision.** If opening the store at startup fails with `Corrupt` (not a database, failed
  integrity check) or `Incompatible` (a foreign database, or a newer schema version), the factory
  renames the file and any `-wal`/`-journal` companion to
  `<path>.quarantined-<UTC yyyymmddThhmmssZ>`, logs
  `event=store_quarantined path=... moved_to=... kind=... error="..."` at error level, and opens a
  new, empty store at `path`. If that also fails, or the rename fails, startup fails with
  `StartupError` as in D4. `CannotOpen`, `Busy` (another instance holds the file), `Full`, `Io`
  and `Internal` are never quarantined; they still fail startup.
- **Alternatives.** Fail startup and let an operator move the file (the original D4); delete the
  file.
- **Reasoning.** A gateway that does not start publishes no live data at all; the quarantined
  file keeps the old backlog for inspection or manual recovery.
- **Risk.** The old backlog is not replayed automatically (e.g. after a downgrade that cannot read
  a newer schema, the newer backlog waits in the quarantined file). Quarantined files are never
  deleted by the gateway and use disk space until an operator removes them (runbook, step 7).

### D19. Pause the replay after consecutive permanent rejections (review answer to Q3)

- **Decision.** `StoreForwardOptions::permanent_pause_threshold` (default 10; 0 = never pause).
  The consumer counts consecutive `Rejected` results with `Permanent` disposition, in any mode;
  `InvalidPoint` never counts (it is about the message, not the broker), and any `Delivered`
  resets the count. The message whose rejection reaches the threshold is not dropped: it is kept
  (written to the store if it was a live point), the consumer enters StoreAndForward with the
  replay paused, and logs
  `event=replay_paused reason=consecutive_permanent_rejections count=N resume_in_ms=...` (error).
  While paused, live points are stored. After `retry_max_delay` the head message is tried once
  more: `Delivered` ends the pause (`event=replay_resumed`); another permanent rejection keeps the
  message and pauses again. Nothing is dropped while paused. Post-review amendments: a probe that
  fails in a retryable way waits the full pause interval again (not the short retry backoff), and
  the pause ends as soon as the store and `pending` are empty (e.g. the probed message reached
  `max_attempts`), instead of holding back the next live point.
- **Reasoning.** A run of permanent rejections of different messages points to a broker-side
  misconfiguration (ACL, authorization) rather than to bad messages, and dropping the backlog would
  be irreversible. The review expects this case to be rare, so the mechanism stays minimal.
- **Risk.** Up to `permanent_pause_threshold - 1` messages are dropped before the pause. If a
  single message really is permanently unacceptable and happens to be the one that trips the
  pause, the replay stays paused until an operator intervenes or the broker accepts it (logged
  every pause).

### Answered questions

- **Q1** attempt cap: yes → D17.
- **Q2** move a corrupt or foreign store aside: yes → D18.
- **Q3** pause after consecutive permanent rejections: yes, kept minimal → D19.
- **Q4** `max_bytes` range 1 KiB–1 TiB: accepted (§8).

## 2. Scope

In scope: YAML configuration of the store, the store-and-forward consumer, batch enqueue in the
store, the publisher interface change, observability, tests, packaging (Docker volume and SQLite
runtime library) and documentation.

Not in scope: multiple publishes in flight, TLS, compression, a store per destination, metrics
export (MVP 4), changing the MQTT session model (clean start, session expiry 0 stay).

## 3. Architecture and threading model

```text
OPC UA worker thread          Modbus worker thread per device
        |                             |
        |  source callbacks: map + edge timestamp + try_push (no I/O, unchanged)
        v                             v
bounded in-memory telemetry queue (unchanged, drop-oldest, runtime.queue_capacity)
        |
        v
single consumer thread ----> ITelemetryPublisher (MqttPublisher, Paho threads)
        |   encode() / publish_encoded() / publish()
        |
        +--> IMessageStore (SqliteMessageStore, one SQLite file)   <- consumer thread ONLY
```

- **Only the consumer thread touches the store** after construction. The factory opens it on the
  main thread before any runtime thread exists; the runtime destroys it after joining the
  consumer. Source callbacks, the publisher's status callback and the monitor thread never call
  the store.
- **No disk I/O on producer or adapter threads.** Source callbacks keep doing only
  `map + timestamp + try_push`. The publisher status callback only updates
  `publisher_connected_` and notifies, as today.
- **Stats without store access.** After each store operation the consumer copies the backlog size
  (`messages`, `bytes`, from the store's in-memory counters) into atomics. `stats()` and the
  monitor's summary read atomics only.
- **The in-memory queue stays in front of the store.** It still decouples producers from the
  consumer and still drops the oldest point when full (e.g. while the consumer waits for a slow
  disk); that is counted in `queue_dropped` as today.
- **Logging.** Mode transitions and store errors are logged by the consumer thread (as
  `event=publish_failed` is today); connection transitions and summaries stay on the monitor
  thread.
- The consumer still wakes at least every `kPopWait` (200 ms) to re-check connectivity and
  shutdown; it never blocks on the state condition variable in store-and-forward mode.

## 4. Interface changes

### 4.1 Output abstraction (`ieg/output/telemetry_publisher.hpp`, ADR-004)

Protocol-neutral: strings only, no MQTT types.

```cpp
// The exact wire form of one telemetry point for this publisher. Opaque to the runtime and the
// store; for MQTT, destination is the topic name and payload the compact JSON document.
struct EncodedMessage
{
    std::string destination;
    std::string payload;
};

struct EncodeResult
{
    EncodedMessage message; // valid only if ok()
    // Non-empty: the point can never be published (treated as InvalidPoint / Permanent).
    std::string error;
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};

class ITelemetryPublisher
{
public:
    // ... start(), stop() unchanged ...

    // Unchanged signature. Now specified as encode(point) + publish_encoded(destination, payload).
    virtual PublishResult publish(const domain::TelemetryPoint& point) = 0;

    // Deterministic: the same point and publisher configuration always give the same bytes. No
    // I/O and independent of the connection; callable before start() and after stop(). Data
    // problems are reported in EncodeResult::error, never thrown.
    [[nodiscard]] virtual EncodeResult encode(const domain::TelemetryPoint& point) const = 0;

    // Publishes bytes produced by encode(), possibly by an earlier process. Same contract as
    // publish(): synchronous, single consumer, NotConnected immediately while disconnected,
    // Stopped before start()/after stop(), never throws for connectivity, broker or data
    // problems. InvalidPoint (Permanent) if destination or payload can never be published as-is
    // (e.g. not a valid MQTT topic name, payload too large).
    virtual PublishResult publish_encoded(std::string_view destination,
                                          std::string_view payload) = 0;
};
```

`MqttPublisher`: `encode()` = `make_topic()` + `encode_payload()` (the code now at the top of
`publish()`); `publish_encoded()` validates the topic (non-empty, valid MQTT UTF-8, no wildcards,
at most 65535 bytes) and the payload size, then runs today's submit-and-wait code; `publish()`
calls both. `MockTelemetryPublisher` gains two `MOCK_METHOD`s. The `InvalidPoint` comment widens
to "the point or encoded message can never be published as-is".

### 4.2 Message store (`ieg/persistence/message_store.hpp`)

```cpp
struct NewMessage
{
    std::string_view topic;
    std::string_view payload;
    StoreTimestamp created_at;
};

class IMessageStore
{
public:
    virtual ~IMessageStore() = default;
    virtual EnqueueResult enqueue(std::string_view topic, std::string_view payload,
                                  StoreTimestamp created_at) = 0;
    // Appends all messages in ONE transaction. The outcome of each message is exactly what the
    // same sequence of enqueue() calls would report: limits and the overflow policy apply message
    // by message (under DropOldest a later message may evict an earlier one of the same batch;
    // under RejectNew messages are refused once full; RejectedTooLarge per message). One result
    // per input, in order. All or nothing: on StoreError nothing is stored and no counter
    // changes. std::invalid_argument (empty topic, topic with NUL) is thrown before anything is
    // written.
    virtual std::vector<EnqueueResult> enqueue_batch(std::span<const NewMessage> messages) = 0;
    virtual std::vector<StoredMessage> peek(std::size_t max_messages,
                                            MessageId after = 0) const = 0;
    virtual std::size_t acknowledge(std::span<const MessageId> ids) = 0;
    virtual std::size_t record_attempt(std::span<const MessageId> ids) = 0;
    virtual std::size_t size() const = 0;
    virtual StoreStats stats() const = 0;
};

class SqliteMessageStore final : public IMessageStore { /* unchanged behavior */ };
```

Existing convenience overloads (`enqueue` without timestamp, single-id `acknowledge` and
`record_attempt`, `empty()`) stay on `SqliteMessageStore`. As implemented in step 2, `peek()`,
`size()` and `stats()` keep `const` in the interface (a recording test double uses `mutable`
state), and `enqueue_batch()` opens its transaction at the first message that is actually written,
so a batch that is refused entirely touches no file. The store remains protocol-neutral: the
runtime maps `destination` to the store's `topic`.

### 4.3 Runtime (`ieg/runtime/gateway_runtime.hpp`)

```cpp
// Used only when the runtime has a message store. Not configurable from YAML (D13).
struct StoreForwardOptions
{
    std::size_t spill_batch{500};                          // points per enqueue_batch()
    std::chrono::milliseconds spill_interval{1000};        // max wait of a popped point in memory
    std::size_t replay_batch{100};                         // messages per acknowledge transaction
    std::chrono::milliseconds retry_initial_delay{500};    // after a retryable publish failure
    std::chrono::milliseconds retry_max_delay{30'000};
    std::chrono::milliseconds store_retry_initial_delay{1000}; // after a StoreError
    std::chrono::milliseconds store_retry_max_delay{60'000};
    std::int64_t max_attempts{10};                // D17; 0 = no cap
    std::size_t permanent_pause_threshold{10};    // D19; 0 = never pause
};

struct RuntimeOptions
{
    // ... queue_capacity, drain_timeout, report_interval unchanged ...
    StoreForwardOptions store_forward{};
};

struct RuntimeStats
{
    // ... existing fields unchanged ...
    std::uint64_t stored{};            // messages written to the store
    std::uint64_t replayed{};          // stored messages delivered (subset of delivered)
    std::uint64_t store_evicted{};     // stored messages deleted by drop_oldest (incl. at open)
    std::uint64_t store_rejected{};    // messages the store refused (reject_new, too large)
    std::uint64_t store_errors{};      // failed store operations (StoreError)
    std::uint64_t permanent_dropped{}; // messages dropped after a permanent failure
    std::size_t backlog_messages{};    // messages in the store now
    std::uint64_t backlog_bytes{};     // their topic + payload bytes
};

class GatewayRuntime
{
public:
    // Existing constructors unchanged (no store: today's behavior).
    // New: with a store (may be null = no store). The runtime takes ownership.
    GatewayRuntime(const config::GatewayConfig& config,
                   std::vector<std::unique_ptr<acquisition::IAcquisitionSource>> sources,
                   std::unique_ptr<output::ITelemetryPublisher> publisher,
                   std::unique_ptr<persistence::IMessageStore> store, RuntimeOptions options);
};
```

`make_gateway_runtime()` builds the store from `config.persistence` (D4). `main()` is unchanged:
it already maps `StartupError` to exit code 2.

### 4.4 Configuration (`ieg/config/gateway_config.hpp`)

```cpp
enum class StoreOverflow : std::uint8_t { DropOldest, RejectNew };
enum class StoreSync : std::uint8_t { Full, Normal };

// Optional "persistence" section; members keep these defaults when it is absent.
struct PersistenceConfig
{
    bool enabled{false};
    std::string path;                                   // required when enabled
    std::size_t max_messages{100'000};
    std::uint64_t max_bytes{std::uint64_t{64} * 1024 * 1024};
    StoreOverflow overflow{StoreOverflow::DropOldest};
    StoreSync sync{StoreSync::Full};
};

struct GatewayConfig { /* ... */ PersistenceConfig persistence; };
```

The configuration layer keeps its own enums (like `MqttQos`) and does not depend on the
persistence library; the factory maps them to `OverflowPolicy` and `SyncMode`. The defaults equal
`MessageStoreOptions`' defaults.

## 5. Consumer state machine (persistence enabled)

Modes of the consumer thread (persistence disabled: the unchanged MVP 2 loop, D2):

| Mode | Meaning | Disk I/O |
|---|---|---|
| **Direct** | store empty and nothing pending; publishes live points as they are popped | none |
| **StoreAndForward** | new points go to the store; when connected the store is replayed oldest first | spill, replay, acknowledge |
| **MemoryOnly** | the store failed (D11); MVP 2 semantics until a store retry succeeds | store retries only |

Consumer-local state: `mode`, `pending` (popped and encoded, not yet stored or published;
at most `spill_batch`), the current replay batch and its delivered/dropped ids, the retry failure
counter and next attempt time, the store failure counter and next store retry time.

Initial mode: StoreAndForward if the store holds messages (`event=store_forward_enter
reason=backlog_at_startup`), otherwise Direct.

### Transitions

| # | From | Event / condition | Action | To |
|---|---|---|---|---|
| 1 | Direct | point popped, publisher connected | `encode()`; `publish_encoded()` | Direct |
| 2 | Direct | `encode()` fails | drop; `invalid_point`, `permanent_dropped`; log | Direct |
| 3 | Direct | result `Delivered` | `delivered` | Direct |
| 4 | Direct | result permanent (`InvalidPoint`, `Rejected`/`Permanent`) | drop; count; log | Direct |
| 5 | Direct | result retryable (`NotConnected`, `Unavailable`, `Timeout`, `Rejected`/`Retryable`, threw) | write the message to the store (+ `record_attempt`); `enter reason=publish_failed`; start backoff unless `NotConnected` | StoreAndForward |
| 6 | Direct | point popped (or in `pending`) while not connected | keep in `pending`; `enter reason=disconnected` | StoreAndForward |
| 7 | StoreAndForward | spill due (D6) | `enqueue_batch(pending)`; `stored`, `store_evicted`, `store_rejected`; discard the current replay batch (it may contain evicted ids) | StoreAndForward |
| 8 | StoreAndForward | connected, no backoff, store non-empty | `peek(replay_batch)`; publish oldest first | StoreAndForward |
| 9 | StoreAndForward | replayed message `Delivered` | remember id; `delivered`, `replayed` | StoreAndForward |
| 10 | StoreAndForward | replayed message permanent | remember id for deletion; `permanent_dropped`; log | StoreAndForward |
| 11 | StoreAndForward | replayed message retryable | `acknowledge(delivered + dropped)`; `record_attempt(id)` if the attempt reached the broker or may have (D17); backoff (`NotConnected`: wait for `Connected`) | StoreAndForward |
| 11a | StoreAndForward | a recorded attempt reaches `max_attempts` (D17) | delete the message; `permanent_dropped`; log `reason=max_attempts` | StoreAndForward |
| 11b | Direct / StoreAndForward | `permanent_pause_threshold` consecutive `Rejected`/`Permanent` (D19) | keep the message (store it if live); `event=replay_paused`; replay paused for `retry_max_delay` | StoreAndForward (paused) |
| 11c | StoreAndForward (paused) | pause elapsed; head message `Delivered` / rejected permanently again | `event=replay_resumed` / keep it and pause again | StoreAndForward |
| 12 | StoreAndForward | replay batch finished | `acknowledge(delivered + dropped)` | StoreAndForward |
| 13 | StoreAndForward | store empty after an acknowledge, connected | `event=store_forward_exit` | Direct (handles `pending`, then the queue) |
| 14 | StoreAndForward | disconnected | pop and spill only (7); no replay | StoreAndForward |
| 15 | any | new `Connected` status | reset retry failure counter and backoff | (same) |
| 16 | Direct / StoreAndForward | `StoreError` from any store call | `event=store_error`; `store_errors`; keep `pending`; schedule store retry | MemoryOnly |
| 17 | MemoryOnly | connected | publish `pending`, then popped points, one attempt each (MVP 2) | MemoryOnly |
| 18 | MemoryOnly | disconnected | do not pop (the memory queue buffers, drop-oldest) | MemoryOnly |
| 19 | MemoryOnly | store retry due and a store call succeeds (`enqueue_batch(pending)` or `size()`) | `event=store_recovered` | StoreAndForward if the store is non-empty, else Direct |
| 20 | any | shutdown (`draining_`) | see §6.3 | Done |

Invariant (strict FIFO, outside MemoryOnly): every message in the store is older than every point
in `pending`, which is older than every point in the memory queue. Rule 5 writes the failed
message before anything newer, rule 6 keeps the popped point at the head of `pending`, and the
mode is left only when the store is empty (rule 13), after which `pending` is published before
the queue.

## 6. Sequences

### 6.1 Outage → reconnect → drain

```text
Source callback    Memory queue    Consumer thread                   Store (SQLite)     Publisher/broker
      | P1            |             Direct: pop P1, encode
      |-------------->|------------> publish_encoded(P1) ---------------------------------> PUBACK: Delivered
      |               |                                                          [broker stops]
      |               |             status Disconnected (publisher worker -> publisher_connected_=false)
      | P2..Pn        |             pop P2: not connected
      |-------------->|             event=store_forward_enter reason=disconnected
      |               |             pop into pending (<= spill_batch or spill_interval)
      |               |             enqueue_batch([P2..Pk]) -------------> 1 transaction (+ fsync if full)
      |               |             ... repeats while disconnected; queue stays nearly empty ...
      |               |                                                          [broker back]
      |               |             status Connected; backoff reset
      |               |             spill due pending ---------------------> enqueue_batch
      |               |             peek(replay_batch) <-------------------- oldest first
      |               |             publish_encoded(m1) -----------------------------------> PUBACK
      |               |             publish_encoded(m2..mK) --------------------------------> PUBACKs
      |               |             acknowledge([m1..mK]) ------------------> 1 transaction
      | Pn+1..        |             (new points keep going to the store between batches)
      |               |             ... until the store is empty ...
      |               |             event=store_forward_exit replayed=N duration_ms=...
      | Pm            |             Direct: pop Pm, publish_encoded (no disk I/O)
```

A retryable failure during replay (e.g. `Timeout` because the connection dropped again)
acknowledges what was delivered, records the attempt and backs off; the failed message stays at
the head of the store.

### 6.2 Startup with a backlog (previous run)

1. `make_gateway_runtime()` opens the store; recovery, integrity check and trim happen in the
   store's constructor. `Corrupt` or `Incompatible` → the file is quarantined and a new store is
   opened (D18). Any other failure → `StartupError`, exit code 2.
2. `start()` logs `event=store_opened path=... backlog_messages=... backlog_bytes=...
   evicted_at_open=...`; the consumer starts in StoreAndForward (`reason=backlog_at_startup`).
3. Points acquired before the first `Connected` go to the store behind the backlog; after
   `Connected` the backlog is replayed first. The backlog is therefore published before any new
   data.

### 6.3 Shutdown (persistence enabled)

`shutdown_locked()` is unchanged in structure: stop sources → close the queue → `draining_` →
wait up to `drain_timeout` for the consumer → if it is not done, `publisher_->stop()` (a blocked
publish returns `Stopped`) → stop the publisher → join → count anything left in the queue as
`shutdown_dropped` → join the monitor → destroy the store after the consumer (clean close and WAL
checkpoint) → `event=stopped`.

Consumer behavior once `draining_` is set:

| Mode at shutdown | Behavior |
|---|---|
| Direct, connected | Publish the queue as today. If the deadline interrupts a publish (`Stopped`), write that message, `pending` and the rest of the queue to the store. A retryable failure switches to StoreAndForward (below). |
| Direct, disconnected | Write `pending` and the queue to the store; exit immediately. |
| StoreAndForward | Acknowledge what the current replay batch delivered; write `pending` and the queue to the store; exit without replaying (D7). |
| MemoryOnly | Connected: publish as MVP 2 until drained or the deadline. Then one last attempt to write what is left to the store; whatever cannot be written is `shutdown_dropped`. |

`event=stopped` gains `stored=` and `backlog_messages=` when persistence is enabled.

## 7. Failure handling

### 7.1 Publish outcomes (persistence enabled)

| Outcome | Disposition | Live point (Direct) | Stored message (replay) |
|---|---|---|---|
| `Delivered` | — | count | acknowledge (batched, D5); `replayed` |
| `NotConnected` | Retryable | store; backoff, reset by the next `Connected` | keep; backoff, reset by the next `Connected` (not recorded, D17) |
| `Unavailable` | Retryable | store; backoff | keep; backoff (not recorded, D17) |
| `Timeout`, `Rejected`+`Retryable`, threw | Retryable | store; `record_attempt`; backoff | keep; `record_attempt`; backoff; at `max_attempts` delete as permanent (D17) |
| `Stopped` | Retryable (shutdown only) | store; exit (§6.3) | keep; exit |
| `InvalidPoint`, `Rejected`+`Permanent`, `encode()` error | Permanent | drop; `permanent_dropped` | acknowledge (delete); `permanent_dropped` |
| the `permanent_pause_threshold`-th consecutive `Rejected`+`Permanent` | Permanent | keep: store it; pause (D19) | keep; pause (D19) |

`Timeout` means the outcome is unknown, so a retry can duplicate the message (at-least-once).

### 7.2 Store outcomes (not errors)

| `EnqueueStatus` | Effect |
|---|---|
| `Stored` | `stored` |
| `StoredEvictedOldest` | `stored`; `store_evicted += evicted` |
| `RejectedFull` (reject_new) | message lost; `store_rejected`; warn once per store-and-forward episode |
| `RejectedTooLarge` | message lost; `store_rejected`; warn (first per streak) |

### 7.3 Store errors (D11)

`StoreError` from `enqueue_batch`, `peek`, `acknowledge`, `record_attempt`, `size` or `stats`
during operation: `event=store_error op=<operation> kind=<Full|Io|Internal|...> native_code=...
error="..." action="memory-only; retry in <ms> ms"` (error level, first per failure streak),
`store_errors += 1`, mode MemoryOnly. A failed `acknowledge` after delivery means those messages
will be published again later (duplicates, never loss). A failed `enqueue_batch` keeps `pending`
in memory (nothing was written: the batch is atomic). Never rethrown, never fatal; the consumer
loop's existing catch (`event=consumer_failed`) remains a last resort only.

### 7.4 Data loss, duplicates and reordering allowed by design

At-least-once starts when a message is **committed to the store**. Before that (memory queue,
`pending`, the point being published in Direct mode) the guarantee is MVP 2's: best effort, in
memory. Audit 3.2 verified the store side with real I/O errors (`RLIMIT_FSIZE`, failures both at
`COMMIT` and in the middle of a batch larger than the page cache): the transaction is rolled back,
no counter moves, and the same handle accepts writes again once the disk does, which is what
MemoryOnly's retry (D11) relies on.

| Where the data is | Event | Effect | Counted in |
|---|---|---|---|
| memory queue, `pending`, Direct-mode publish | crash, `kill -9`, power loss | lost (never durable; `pending` holds at most `spill_batch` points or `spill_interval`, D6) | — |
| memory queue | full (disconnected in MemoryOnly, or producers faster than the consumer) | oldest point dropped | `queue_dropped` |
| store with `sync: normal` | power loss or OS crash | the most recent committed transactions | — |
| store full, `drop_oldest` (also at open with lower limits) | new message | oldest stored message dropped | `store_evicted` |
| store full (`reject_new`) or message larger than `max_bytes` | new message | new message dropped | `store_rejected` |
| any | `InvalidPoint`, `encode()` error, `Rejected`+`Permanent` below the pause threshold (D19) | dropped | `permanent_dropped` (+ `invalid_point`) |
| any | `max_attempts` attempts that reached the broker or may have (D17) | dropped, although a `Timeout` may in fact have been delivered | `permanent_dropped` |
| live point in MemoryOnly | retryable failure | dropped after one attempt (MVP 2) | `memory_only_dropped` |
| `pending` and queue at shutdown | store unavailable | dropped | `shutdown_dropped` |
| store file corrupt or of another schema | startup | moved aside, not deleted (D18); the gateway starts empty | `event=store_quarantined` |

Duplicates (never a loss): a retry after `Timeout` (outcome unknown); a crash, or a failed
`acknowledge` followed by a crash, after `PUBACK` but before the store acknowledge (at most
`replay_batch` messages, D5); a publish interrupted by shutdown. Order: strict FIFO except in
MemoryOnly, where live points may overtake the stored backlog (D11); evictions leave gaps but
never reorder.

### 7.5 Residual risks (audits 3.2 and 3.3)

Known consequences of the current policies, documented rather than changed; none is a defect of
the implementation. Changing any of them is a policy decision for a later increment.

| Risk | Behaviour and bound | Operator signal |
|---|---|---|
| Long pause after permanent rejections (D19) | A head message the broker keeps rejecting permanently (e.g. an ACL that denies its topic) pauses the replay indefinitely; it is probed every `retry_max_delay` (30 s). Everything behind it, live data included, waits in the store. | `event=replay_paused` (error) at every probe, `mode=paused` |
| Saturation with `reject_new` | While the replay cannot drain (outage, pause), the store fills and every new message is refused: the newest data is lost, the oldest kept. With `drop_oldest` the oldest are evicted instead. | `store_rejected`, `event=store_rejected` (warn, first per episode) |
| Duplicates after `Timeout` | The outcome of a `Timeout` is unknown, so the retry may publish the message a second time (up to `max_attempts` times). Consumers must tolerate duplicates (at-least-once). | `timeout` |
| Limits of the loss counters | `permanent_dropped` also counts a message dropped at `max_attempts` after `Timeout`s, which the broker may in fact have received; points lost in memory on a crash, and committed transactions lost on a power loss with `sync: normal`, are not counted anywhere (the process is gone). | — |
| MemoryOnly (D11) | While the store fails: MVP 2 semantics (one attempt per live point, `memory_only_dropped` for retryable failures), no FIFO with respect to the stored backlog, and the pause of D19 does not apply: permanent rejections are dropped (`permanent_dropped`), however many. | `event=store_error`, `mode=memory_only`, `store_errors` |
| Consecutive rejections across MemoryOnly | D19 counts consecutive permanent rejections "in any mode", so the count is neither reset on entering nor on leaving MemoryOnly: if the store recovers after `permanent_pause_threshold` or more consecutive rejections, the first permanent rejection afterwards pauses at once. Deliberate (the rejections really are consecutive), not a defect; nothing is lost by it. Proposal for review: keep it; the alternative of resetting the count on recovery would let up to `permanent_pause_threshold - 1` more messages be dropped before the pause. | `event=replay_paused count=N` with N above the threshold |
| Third-party data races under TSan | Paho MQTT C 1.3.16 writes client fields and two globals without its lock (`MQTTAsync_connect`, `setRetryLoopInterval`, `MQTTAsync_sendThread`); open62541 1.4.21 reports a lock-order inversion inside one thread. Reproduced and suppressed narrowly in `scripts/ci/tsan-suppressions.txt` (each entry justified); no report involves gateway code. The Paho races are on configuration values written once per connect and are not known to cause misbehaviour, but they are undefined behaviour in the dependency. | the TSan CI job |

## 8. Configuration schema

```yaml
persistence:                      # optional section; absent = disabled
  enabled: true                   # YAML boolean, default false
  path: /var/lib/ieg/store.db     # required when enabled; parent directory must exist
  max_messages: 100000            # default 100000
  max_bytes: 67108864             # topic + payload bytes, default 64 MiB
  overflow: drop_oldest           # drop_oldest (default) | reject_new
  sync: full                      # full (default) | normal
```

| Key | Required | Values |
|---|---|---|
| `enabled` | no | unquoted `true`/`True`/`TRUE` or `false`/`False`/`FALSE` (YAML 1.2 core schema); `yes`, `no`, `on`, `off`, `1`, `0` and quoted strings are rejected; default `false` |
| `path` | when `enabled: true` | non-empty string without NUL; relative = relative to the working directory (D15) |
| `max_messages` | no | integer 1–100000000; default 100000 |
| `max_bytes` | no | integer 1024–1099511627776 (1 KiB–1 TiB); default 67108864 |
| `overflow` | no | `drop_oldest`, `reject_new`; default `drop_oldest` |
| `sync` | no | `full`, `normal`; default `full` |

- Unknown keys are rejected, and all problems are reported at once with file, line and path, as
  for the other sections. With `enabled: false` the other keys are still validated if present
  (typos are caught) and `path` is optional.
- The loader does no filesystem access. Whether the file can be opened is checked by the factory
  (D4).
- Absent or disabled: no store is created, no file is touched, and behavior, stats and logs are
  identical to today.

## 9. Observability

New `RuntimeStats` fields (§4.3): `stored`, `replayed`, `store_evicted`, `store_rejected`,
`store_errors`, `permanent_dropped`, `memory_only_dropped`, `backlog_messages`, `backlog_bytes`.
They stay 0 when persistence is disabled (D12). `memory_only_dropped` (post-review amendment)
counts live points dropped after a retryable publish failure while MemoryOnly.

Summary log, only when persistence is enabled (counters are deltas, backlog values absolute):

```text
event=telemetry_summary delivered=... enqueued=... queue_dropped=... no_value=... publish_failed=...
  queue_depth=... queue_high_watermark=... mode=store_forward stored=... replayed=...
  store_evicted=... store_rejected=... store_errors=... permanent_dropped=...
  memory_only_dropped=... backlog_messages=... backlog_bytes=...
```

(`mode=direct|store_forward|paused|memory_only` is a small addition beyond the prescribed fields.) The
line is logged at WARN when data was lost in the interval (`queue_dropped`, `no_value`,
`permanent_dropped`, `store_evicted`, `store_rejected`, `memory_only_dropped`) or `store_errors`
increased; otherwise at DEBUG, as today. Failed publishes alone (`publish_failed`) do not make it
a warning with a store: they are retried, not lost.

New events (consumer thread unless noted):

| Event | Level | Fields |
|---|---|---|
| `store_opened` (in `start()`) | info | `path` (absolute), `backlog_messages`, `backlog_bytes`, `max_messages`, `max_bytes`, `overflow`, `sync`, `evicted_at_open` |
| `store_forward_enter` | info | `reason=disconnected\|publish_failed\|backlog_at_startup\|store_recovered`, `status` (for publish_failed), `backlog_messages`, `backlog_bytes` |
| `store_forward_exit` | info | `replayed` (in this episode), `duration_ms` |
| `store_error` | error | `op`, `kind`, `native_code`, `error`, `action` |
| `store_recovered` | info | `failed_operations`, `backlog_messages`, `probe` (`write` or `read`) |
| `store_quarantined` (factory) | error | `path`, `moved_to`, `kind`, `error` |
| `replay_paused` | error | `reason=consecutive_permanent_rejections`, `count`, `resume_in_ms` |
| `replay_resumed` | info | `paused_ms` |
| `publish_failed` | warn | as today plus `action=stored\|retry\|dropped` and `attempts` for stored messages; first of a streak only |

With persistence disabled, `event=started`, `event=telemetry_summary`, `event=publish_failed`
and `event=stopped` keep their exact current text.

## 10. Existing behaviors that change

With persistence **disabled** (the default), no runtime behavior changes and every existing
test runs unchanged. Visible changes even then:

- `ITelemetryPublisher` has two more pure virtual functions (D1); `MockTelemetryPublisher` is
  extended.
- `RuntimeStats` and `RuntimeOptions` have new fields (zero/default when unused).
- The config loader accepts a top-level `persistence` key (before: "unknown key").
- The gateway executable links SQLite, so the Docker runtime stage needs `libsqlite3-0`
  (`docker/gateway/Dockerfile` currently says it does not).

With persistence **enabled**:

| Existing behavior (test) | Today | With persistence |
|---|---|---|
| `GatewayRuntime.FailedPublishesAreCountedAndNotRetried` | exactly one attempt per point; every failure loses the point | retryable failures are stored and retried until delivered; only permanent failures drop the point; failure counters count attempts. The test is kept as is (it runs without a store); a counterpart covers the new behavior |
| `GatewayRuntime.WaitsWhileDisconnectedAndBuffersTheMostRecentPoints` | consumer does not pop while disconnected; the queue keeps the newest `queue_capacity` points | consumer pops and writes to disk; the store keeps the oldest data up to its limits (drop_oldest evicts the oldest *stored* message) |
| `GatewayRuntime.PausesWhenThePublisherDisconnects` | pauses | keeps spilling |
| `GatewayRuntime.DrainDeadlineInterruptsBlockedPublishAndCountsLeftovers` | `stopped_in_flight=1`, `shutdown_dropped=2` | `stopped_in_flight=1`, `stored=3`, `shutdown_dropped=0` |
| `GatewayRuntime.ShutdownWhileDisconnectedDoesNotWaitForDrain` | `shutdown_dropped=3` | `stored=3`, `shutdown_dropped=0`; still no waiting |
| held point (disconnect after pop) | published first after reconnect; dropped at shutdown | written to the store |
| restart | queued points lost | backlog replayed before new data |
| latency | live data published immediately when connected | live data waits behind an existing backlog (D16) |
| duplicates | never re-sent | possible after `Timeout`, after a crash before acknowledge (at most `replay_batch`), after a shutdown-interrupted publish |
| shutdown duration | at most `drain_timeout` plus teardown | plus one store transaction (D7) |
| `event=publish_failed` note "point dropped (no retry in MVP 1)" | always | replaced by `action=...` when persistence is enabled |

Documentation that described the old behavior was updated in step 7: `ARCHITECTURE.md` (§1,
§2.5–§2.8, §3–§8), `RUNBOOK.md` (sections 1, 11, 13, 14 and the new section 18), `README.md`,
`CHANGELOG.md` and `THIRD_PARTY_NOTICES.md`. The code comments of `PublishStatus::NotConnected`
(`gateway/include/ieg/output/telemetry_publisher.hpp`) and of `TelemetryQueue`
(`gateway/include/ieg/core/telemetry_queue.hpp`), which described only the behavior without
persistence, were updated in audit 3.6.

## 11. Test plan

Every step runs the full suite on gcc and clang (Debug; Release in steps 4, 5 and 7) with
`IEG_MOSQUITTO` and `IEG_SIMULATOR_PYTHON` set: 0 failed, 0 skipped. New integration tests use the
existing skip-unless-variable-set mechanism, so they count as skipped (not failed) if the
variables are missing; the reports must show 0 skipped.

### Store (step 2, `gateway_tests`)

- `enqueue_batch`: empty batch; ids increasing and FIFO across batch and single enqueues; exact
  bytes; one transaction (a committed batch survives the child-process crash used by the existing
  recovery test).
- Equivalence: for both policies and for message, byte and too-large limits, the per-message
  results, the stored content and the stats equal those of the same sequence of `enqueue()` calls
  on a twin store (including a batch larger than `max_messages`, which evicts within itself).
- Atomicity: an invalid message anywhere in the batch throws `std::invalid_argument` and nothing
  is stored.
- `SqliteMessageStore` is usable through `IMessageStore` (all existing store tests still pass).

### Publisher (step 2)

- `encode()` topic and payload equal today's `make_topic()`/`encode_payload()` output; errors for
  invalid asset/tag and non-finite doubles, with the same detail text as `publish()`'s
  `InvalidPoint`.
- `encode()` works before `start()` and after `stop()`.
- `publish_encoded()`: `Stopped` before start and after stop; `NotConnected` while disconnected;
  `InvalidPoint`/`Permanent` for an empty topic, wildcards, invalid UTF-8, more than 65535 bytes.
- Mosquitto integration: `publish_encoded(encode(p))` delivers a byte-identical payload on the
  same topic as `publish(p)`; QoS 1, no retain.

### Configuration (step 3)

Absent section → defaults; `enabled: true` without `path` → error; `enabled: false` without
`path` → ok; every key's type and range errors; quoted `"true"` rejected; enum values; unknown
key; several problems at once; the example configurations still load.

### Runtime (steps 4–5, `gateway_tests`, mocks plus a real `SqliteMessageStore` on temporary files)

Test doubles: `RecordingStore` (wraps a real store; records calls and thread ids) and
`FaultInjectingStore` (throws `StoreError` of a chosen kind for chosen operations until
cleared).

1. Disabled: no file is created; the new counters stay 0; `encode()`/`publish_encoded()` are
   never called (the unchanged loop uses `publish()`); all existing runtime tests unchanged.
2. Direct mode with a store: zero store calls while connected and healthy.
3. Disconnect → `store_forward_enter`; points written in batches (`stored`), nothing dropped.
4. Reconnect → replay oldest first with byte-identical destination/payload; acknowledged; store
   empty → `store_forward_exit`; the next point is published directly.
5. Strict FIFO: points acquired during replay are published after the whole backlog.
6. Each retryable outcome in Direct mode → message stored with `attempts >= 1`, retried after the
   backoff, delivered once; `NotConnected` waits for `Connected`.
7. Permanent outcomes from the store → deleted, `permanent_dropped`, replay continues.
8. `encode()` error → never stored; `invalid_point` and `permanent_dropped`.
9. Startup with a pre-filled store → backlog published before points acquired after start.
10. At-least-once: a message whose publish is interrupted is still in the store after a stop
    and is published by a new runtime on the same file.
11. Store errors (Full, Io, Internal on enqueue, peek, acknowledge): logged and counted, memory-only
    behavior, no crash, no hang; recovery after the fault is cleared resumes store-and-forward.
12. Overflow: `drop_oldest` counts `store_evicted`; `reject_new` counts `store_rejected`.
13. Shutdown: disconnected → leftovers stored, no drain wait; deadline in Direct mode →
    in-flight plus leftovers stored; store-and-forward → no replay during shutdown; failing store
    at shutdown → `shutdown_dropped`.
14. Thread confinement: every store call ran on the consumer thread (not the adapter or test
    thread).
15. Stats and logs: backlog values track the store; the summary line has the new fields only
    when enabled (captured with a test sink).
16. Factory: unwritable directory and locked file (second instance) → `StartupError`; disabled →
    no file.
17. Attempt cap (D17): `Timeout` and retryable rejections are recorded and drop the message at
    `max_attempts`, also across a restart; `NotConnected`/`Unavailable` are not recorded.
18. Quarantine (D18): corrupt file, foreign database and newer schema version are moved aside
    (with their companions) and a new store is used; `Busy` is never quarantined.
19. Pause (D19): `permanent_pause_threshold` consecutive permanent rejections keep the message and
    pause; a later `Delivered` resumes; `InvalidPoint` does not count; live points are stored while
    paused.

### Integration and end-to-end (step 6, `gateway_integration_tests`)

- Broker outage: gateway with persistence, stop Mosquitto for several seconds, restart it. The
  subscriber receives the outage-period messages per topic in order of `source_timestamp`, and
  the simulator's monotonically increasing `production_count` shows no gap. Then back to Direct
  mode.
- Restart with backlog: broker down, gateway collects, SIGTERM, broker up, gateway restarted
  with the same file: the first messages received carry timestamps from before the restart.
- Startup failure: unusable `persistence.path` → exit code 2 with
  `event=startup_validation_failed`.
- Existing end-to-end tests unchanged (persistence disabled); no store file appears.

### Packaging (step 6)

Dockerfile runtime stage installs `libsqlite3-0` and provides a writable `/var/lib/ieg` for the
`gateway` user; Compose mounts a named volume there; an example configuration with persistence.
The Compose smoke tests need Docker (CI jobs `compose-demo`, `compose-demo-mvp2`).

## 12. Implementation plan

Each step ends green on the full CI matrix (gcc and clang with `-DGATEWAY_WARNINGS_AS_ERRORS=ON`,
all tests passing with 0 skipped, clang-format clean, no new clang-tidy warnings) and with a
report.

### Step 2 — store batch enqueue and publisher interface

- `message_store.hpp`/`sqlite_message_store.cpp`: `IMessageStore`, `NewMessage`,
  `enqueue_batch()` (one transaction; the existing single-message logic reused per message inside
  it).
- `telemetry_publisher.hpp`: `EncodedMessage`, `EncodeResult`, `encode()`, `publish_encoded()`;
  widened `InvalidPoint` comment.
- `mqtt_publisher.hpp/.cpp`: split `publish()` into `encode()` + `publish_encoded()`, topic
  validation for pre-encoded destinations (new helper in `mqtt/topic.hpp`, e.g.
  `topic_name_error()`).
- `tests/output/mock_telemetry_publisher.hpp`: two new mock methods.
- Tests: store and publisher tests from §11, Mosquitto integration tests.
- ADR-004 accepted with the design review. The runtime is not touched.
- Done. In addition: `docs/DEV_ENVIRONMENT.md` (setting up an offline build environment).

### Step 3 — YAML configuration

- `gateway_config.hpp`: `PersistenceConfig`, `StoreOverflow`, `StoreSync`.
- `config_loader.cpp`: `parse_persistence()`, a `read_bool()` helper, `persistence` added to the
  root keys.
- Tests in `tests/config/` (new `persistence_config_test.cpp`).
- The configuration is parsed but not yet used (the factory ignores it; documented in the
  report).
- Done. `path` is kept verbatim (no `~` expansion, no resolution); `persistence.path` is validated
  even when disabled; the repository examples keep persistence disabled until step 6.

### Step 4 — runtime integration

- `gateway_runtime.hpp`: `StoreForwardOptions`, new `RuntimeStats` fields, constructor with a
  store.
- `gateway_runtime.cpp`: store-and-forward consumer loop (§5, §6), shared accounting helpers,
  backlog atomics, summary and event logs (§9), shutdown (§6.3). The MVP 2 loop stays unchanged.
- `runtime_factory.cpp`: open the store from `config.persistence`, quarantine a corrupt or
  foreign file (D18), map other errors to `StartupError`.
- Attempt cap (D17) and replay pause (D19) in the consumer.
- `gateway/CMakeLists.txt`: `gateway_runtime` links `gateway_persistence`.
- Verification: the existing suite unchanged and green; gcc and clang Release builds as well.
- Done. Also moved forward from step 6 because the executable now links SQLite:
  `docker/gateway/Dockerfile` installs `libsqlite3-0` in the runtime stage (without it the image
  would not start). The volume, example configuration and Compose changes remain in step 6.

Implementation notes (step 4), where the implementation refines the design above:

- The consumer is `detail::StoreForwardConsumer` (`gateway/src/runtime/store_forward_consumer.*`);
  the runtime's counters moved into `detail::RuntimeCounters` (`runtime_counters.hpp`), shared by
  both consumer loops. The MVP 2 loop is otherwise unchanged.
- Rule 5 of §5: a live message whose publish fails in a retryable way stays at the head of the
  in-memory `pending` list (its failed attempts counted there) and the mode becomes
  StoreAndForward with a backoff. It is written to the store when the next spill is due
  (`spill_interval`, `spill_batch`); if the backoff ends first and the store is still empty, the
  mode returns to Direct and the message is retried without any disk I/O. Attempts counted in
  memory are recorded with `record_attempt()` when the message is stored.
- Every retryable outcome (including `NotConnected`) starts the backoff; a new `Connected` status
  resets it, so in practice `NotConnected` waits for the reconnect without spinning.
- `stored`, `store_evicted` and `store_rejected` mirror the store's own counters (`StoreStats`,
  since the store was opened; `store_evicted` therefore includes the trim at open).
- `event=store_opened` (and `event=store_quarantined`) are logged by `make_gateway_runtime()`
  (component `gateway`) when the store is opened, not by `start()`. `event=started` gains
  `persistence=enabled backlog_messages=N` when a store is configured.
- `event=publish_failed` uses `source=live|store` and `action=retry|dropped` (instead of
  `action=stored|retry|dropped`). Further events: `event=message_dropped reason=max_attempts`
  (every drop), `event=store_full` and `event=store_rejected` (first per store-and-forward
  episode), `event=store_retry_failed` (debug), `event=shutdown_not_stored` (points that could not
  be stored at shutdown) and `event=publish_threw`.
- StartupError messages for the store name the absolute path and the error kind, e.g.
  `cannot open the message store: '/var/lib/ieg/store.db' (Busy): ...`.
- After a `Stopped` result (drain deadline) the consumer makes no further publish attempt, so
  `stopped_in_flight` counts the interrupted publish once.

### Step 5 — runtime unit tests

- `tests/runtime/store_forward_runtime_test.cpp` (new) with `RecordingStore`,
  `FaultInjectingStore` and a log-capturing sink; cases 1–16 of §11.
- Fixes found by the tests. Release builds as well.
- Done. `tests/runtime/store_forward_runtime_test.cpp` (31 tests: a scriptable `FakePublisher` with
  a gate that holds publishes, a `TestStore` wrapping a real `SqliteMessageStore` that records
  every call with its thread and injects `StoreError`s, and `tests/runtime/log_capture.hpp`, which
  adds a capturing sink to the default logger at static initialization, without changing any log
  level); `tests/runtime/persistence_factory_test.cpp` (5 tests: disabled, opened
  and logged, missing directory, `Busy` never quarantined, the three quarantine cases);
  `quarantine_store_file()` tests in `tests/persistence/sqlite_message_store_test.cpp` (4).
  Covered: cases 1–19 of §11. The tests found no defect in the step 4 code; three of their own
  log assertions had to wait for the consumer thread's log line.

### Step 6 — integration tests and packaging

- `tests/integration/gateway_end_to_end_test.cpp`: outage/replay, restart with backlog, startup
  failure (Mosquitto start/stop via the existing `MosquittoProcess`).
- `docker/gateway/Dockerfile` (`libsqlite3-0`, `/var/lib/ieg`), `compose.yaml` /
  `compose.mvp2.yaml` (named volume), an example configuration with `persistence`, and optionally
  an outage step in the smoke scripts.
- Docker is required for the Compose smoke tests; if the environment has none, the report says so.
- Done, with these choices:
  - The outage is simulated with `tests/integration/tcp_proxy.hpp` between the gateway and
    Mosquitto instead of restarting the broker, so the test subscriber (directly on the broker)
    never misses a message and the checks are exact. New end-to-end tests: outage bridged without
    loss or reordering, backlog
    published first after a gateway restart (exactly the stored messages, then only new data),
    unusable store path → exit code 2, disabled persistence → no file.
  - Acceptance criterion of the outage test, changed in audit 3.6: it first required the largest
    gap between consecutive `source_timestamp`s of the oven temperature to stay below 2 s. That
    measured the simulator and OPC UA sampling, not the gateway: in the tests the simulator ticks
    every 100 ms, the client samples every 200 ms (so half of the values are never acquired, by
    design), and the acquisition stalls for about 0.8 s now and then (1 of 10 unloaded runs, 4 of
    30 under CPU load, before, during and after the outage alike); one run failed at 2 019 ms with
    no loss in the gateway's counters. The test now checks the contract directly: the distinct
    messages the subscriber received plus the backlog left at shutdown equal the valued points
    the gateway acquired (`received - no_value`), points were acquired during the outage and after
    it, and the order holds. A mutation that silently drops one replayed message fails it (102 of
    103); 50 runs with eight CPU-bound processes in parallel and 20 runs without them (a parallel
    build still running) all passed.
  - `docker/gateway/Dockerfile`: `/var/lib/ieg` owned by the `gateway` user (created with an
    explicit `--user-group`). No `VOLUME` instruction (it would create anonymous volumes).
  - `configs/gateway.persistence.example.yaml` (the MVP 1 demo configuration plus `persistence:`)
    and `compose.persistence.yaml` (MVP 1 demo with that configuration and a named volume). The
    existing demos and their configurations are unchanged, so `configs/gateway.example.yaml` still
    runs locally without `/var/lib/ieg`.
  - No new Compose smoke test or CI job: neither could be run here (no Docker), and the
    end-to-end tests above cover the behavior with the real executable. Adding an outage step to a
    smoke script is left for an environment with Docker.

### Step 7 — documentation and final hardening

- `ARCHITECTURE.md` (§2.5, §2.8 → implemented, §3, §4, §5, §6, §8), `RUNBOOK.md` (enabling
  persistence, sizing `max_bytes` against free disk, `sync` choice for flash, inspecting the
  backlog with `sqlite3`, moving a corrupt file aside, topic-prefix changes and backlogs),
  `README.md`, `CHANGELOG.md`, code comments listed in §10, this document's status.
- Hardening: gcc/clang Debug and Release, clang-tidy, and optionally a ThreadSanitizer run of the
  runtime tests. Review of the risks listed in §1.
- Done (documentation only; no code change and no test run in this step). The hardening runs were
  done in steps 4–6: the full matrix in all four configurations, a clean clang-tidy build without
  new warnings and a ThreadSanitizer run of the runtime, queue and store-concurrency tests without
  reports. The two code comments listed at the end of §10 remain to be updated.

## 13. Deferred

- Several publishes in flight (replay throughput, D16).
- Exposing `max_attempts`, `permanent_pause_threshold` and the other `StoreForwardOptions` in YAML
  (D13).
- Backlog age in the summary (oldest `created_at`), exporting metrics (MVP 4).
- Store encryption, compression, per-destination stores.
