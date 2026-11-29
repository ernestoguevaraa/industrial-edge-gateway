# Industrial Edge Gateway v0.3.0 — MVP 3: SQLite store-and-forward

> **Status: experimental pre-release.** Published as a GitHub *pre-release* (tag `v0.3.0`),
> not as a stable release: it is meant for evaluation and is **not production-ready**. It
> contains MVP 3 as merged into `main` with pull request #3.

v0.3.0 adds optional **store-and-forward**: while the MQTT broker is unreachable, or a publish
fails in a way that a retry can fix, telemetry is written to a local SQLite file and published
later, oldest first and byte-identical, also after a gateway restart. It is **disabled by
default**: without a `persistence:` section the gateway behaves exactly as v0.2.0.

Like v0.1.0 and v0.2.0 this is an **experimental reference implementation, not a
production-ready product**: no authentication, no TLS, an unencrypted store file, and capacity
figures measured on one development laptop only (see [Security](#security) and
[Known limitations and risks](#known-limitations-and-risks)).

## What's new

- **Store-and-forward** (`persistence:` YAML section). Points are written to the store in
  batches (up to 500 points, at most about once per second) while the broker is down or after a
  retryable publish failure; the backlog is replayed oldest first when the connection is back,
  and new points are published only after it (strict FIFO). A stored message is deleted only
  after the broker acknowledged it (QoS 1 PUBACK): **at-least-once** delivery.
- **Retries**: retryable failures are retried with backoff (500 ms up to 30 s, reset by a new
  connection). A stored message is dropped after 10 failed attempts that reached the broker
  (`Timeout`, retryable rejection). Permanent failures drop the message; 10 consecutive
  permanent broker rejections **pause** the replay instead (probed every 30 s, nothing dropped
  while paused).
- **Store errors never stop the gateway**: on a write or read error (disk full, I/O) it continues
  without the store (MemoryOnly, the v0.2.0 behaviour) and retries the store with backoff (1 s up
  to 60 s). A corrupt or foreign store file found at startup is moved aside
  (`<path>.quarantined-<timestamp>`) and replaced by an empty store; any other open failure is a
  startup error (exit code 2).
- **Shutdown**: points not delivered within the drain timeout are written to the store instead of
  being dropped.
- **Persistent message store** (`ieg::persistence::SqliteMessageStore` behind `IMessageStore`):
  bounded FIFO with message and byte limits, `drop_oldest` / `reject_new`, WAL journal with
  selectable `synchronous` level, exclusive file lock, integrity check and schema version.
- **Observability**: new counters (`stored`, `replayed`, `store_evicted`, `store_rejected`,
  `store_errors`, `permanent_dropped`, `memory_only_dropped`, `backlog_messages`,
  `backlog_bytes`), `mode=direct|store_forward|paused|memory_only` in the summary line, and events
  for every store-and-forward transition (`store_opened`, `store_forward_enter/exit`,
  `store_error`, `store_recovered`, `replay_paused/resumed`, `message_dropped`, ...).
- **Demo**: `compose.persistence.yaml` (the MVP 1 demo with persistence and a named volume).
- **CI**: AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer and ThreadSanitizer jobs,
  a Compose smoke test of the persistence demo, a CTest timeout, clang-tidy warnings as errors and
  integration tests that fail instead of skipping when their dependencies are missing.
- **Benchmarks** of the store-and-forward path (`-DGATEWAY_BUILD_BENCHMARKS=ON`, off by default;
  [docs/MVP3_PERFORMANCE.md](docs/MVP3_PERFORMANCE.md)).

## Requirements

- Everything v0.2.0 needs: Linux (built and tested on Ubuntu 24.04 x86_64), CMake >= 3.25,
  GCC 13 or Clang 18 with C++20, `libmbedtls-dev`, `libmodbus-dev` 3.1.10 (`libmodbus5` to run).
- **New: SQLite >= 3.35** — `libsqlite3-dev` to build (checked by CMake), `libsqlite3-0` where the
  gateway runs. The executable links SQLite also when persistence is disabled. Ubuntu 24.04 ships
  3.45.1; the store re-checks the runtime library version when it opens.
- The store's directory must exist and be writable by the gateway user.

## Delivery semantics

| Situation | Outcome |
|---|---|
| Broker reachable, store empty (Direct mode) | published as in v0.2.0; nothing written to disk |
| Broker unreachable or retryable failure | written to the store, replayed later, oldest first |
| Process crash, `kill -9`, power loss | points not yet written (memory queue, up to 1 s of pending points) are lost; committed ones survive (with `sync: normal`, the last transactions may be lost on a power loss) |
| Crash after PUBACK, before the store acknowledge | the message is published again after restart (duplicate, at most one replay batch of 100) |
| `Timeout` (outcome unknown) | retried: possible duplicate |
| Store full | `drop_oldest` (default) evicts the oldest stored messages; `reject_new` refuses new ones |
| Permanent rejection / unencodable point / 10 attempts that reached the broker | dropped and counted (`permanent_dropped`) |
| Store failing (MemoryOnly) | live points get one publish attempt (`memory_only_dropped` on retryable failure); the stored backlog is kept and replayed after recovery; live data may overtake it |

The complete table, with the counter of every loss, is in
[docs/MVP3_STORE_AND_FORWARD_DESIGN.md §7.4](docs/MVP3_STORE_AND_FORWARD_DESIGN.md#74-data-loss-duplicates-and-reordering-allowed-by-design);
the residual risks of the policies are in §7.5. Consumers must tolerate duplicates.

## Configuration

```yaml
persistence:
  enabled: true
  path: "/var/lib/ieg/store.db"   # the parent directory must exist
  max_messages: 100000            # oldest dropped beyond this (drop_oldest)
  max_bytes: 67108864             # topic + payload bytes (64 MiB), not the file size
  overflow: drop_oldest           # drop_oldest | reject_new
  sync: full                      # full (survives power loss) | normal (fewer fsyncs)
```

Full example: [configs/gateway.persistence.example.yaml](configs/gateway.persistence.example.yaml);
operation: [docs/RUNBOOK.md](docs/RUNBOOK.md) section 18.

## Demo

```bash
docker compose -f compose.persistence.yaml up --build -d --wait
docker compose -f compose.persistence.yaml exec mosquitto mosquitto_sub -t 'industrial/#' -v
docker compose -f compose.persistence.yaml stop mosquitto     # telemetry is stored
docker compose -f compose.persistence.yaml start mosquitto    # backlog replayed oldest first
docker compose -f compose.persistence.yaml down               # add -v to delete the backlog
scripts/compose-mvp3-smoke-test.sh                            # the automated check (CI)
```

## Upgrading from v0.2.0

**No action needed:**
- v0.1.0 and v0.2.0 YAML configurations are valid unchanged and behave identically
  (persistence is off without a `persistence:` section).
- MQTT topics, payload fields, timestamps, QoS 1 and retain false are unchanged; stored messages
  are published byte-identical to what would have been published live.
- The `compose.yaml` and `compose.mvp2.yaml` demos are unchanged.

**Build and deployment:**
- Install `libsqlite3-dev` to build and `libsqlite3-0` where the gateway runs.
- Container images: the runtime image installs `libsqlite3-0`, creates the `gateway` user with an
  explicit group and provides `/var/lib/ieg` (owned by it) for the store; mount a volume there to
  keep the backlog across container recreation. The persistence demo uses the image tag
  `ieg/edge-gateway:mvp3`.

**Logs** (if you parse them): without persistence the log lines are unchanged. With persistence
the summary line and `event=started`/`event=stopped` gain fields, and new events appear (see
[CHANGELOG.md](CHANGELOG.md)).

**Embedding the C++ libraries** (not needed for the executable) — source-incompatible changes:
- `ITelemetryPublisher` has two new pure virtual functions, `encode(point)` and
  `publish_encoded(destination, payload)` ([ADR-004](docs/adr/004-publish-pre-encoded-messages.md));
  other implementations of the interface must add them. `publish(point)` is specified as both
  together.
- `GatewayRuntime` gains a constructor taking an `IMessageStore`; `RuntimeOptions` gains
  `store_forward`, `RuntimeStats` the counters above, `GatewayConfig` the `persistence` section.

## Capacity and performance

Measured on one laptop (i7-1260P, WSL 2, virtual disk with a 5 ms fdatasync, broker on loopback):
**observations of that host, not guarantees**; see
[docs/MVP3_PERFORMANCE.md](docs/MVP3_PERFORMANCE.md) for the method, sample sizes and commands
to repeat them on the target hardware.

- Storing is cheap: 1 000 messages/s cost about 2 commits/s and under 4 % of one core with
  `sync: full`; 20 000 messages/s were sustained for 30 s.
- The replay publishes one QoS 1 message at a time and waits for its PUBACK: 3 000-6 000
  messages/s with the broker on the same host. Its rate is bounded by the broker round-trip time
  (a broker 5 ms away bounds it at about 200 messages/s), and live data waits behind the backlog.
- Disk: observed about 1.4 × `max_bytes` + 8 MiB (the limits count only topic + payload bytes).
  The store file never shrinks; free pages are reused.
- On a full disk the backlog is kept but cannot be replayed until space is freed, and new
  telemetry is not stored meanwhile.

## Security

- Unchanged from v0.2.0: the demos are development environments (anonymous MQTT without TLS,
  OPC UA SecurityPolicy None, plaintext Modbus TCP; host ports bound to 127.0.0.1, non-root
  containers). The libmodbus 3.1.10 advisories of the v0.2.0 notes still apply.
- The store file is a plain, unencrypted SQLite database containing the telemetry payloads.
  Protect its directory (the image creates `/var/lib/ieg` with mode 0750 for the `gateway` user).
- SQLite comes from the distribution (`libsqlite3-0`); track its security updates.
- A corrupt or foreign store file is never overwritten: it is moved aside and kept.

## Known limitations and risks

- **Experimental**: not production-ready; capacity figures come from one development laptop.
- Long pause after permanent rejections: a head message the broker keeps rejecting permanently
  pauses the replay indefinitely (probed every 30 s; everything behind it waits).
- `reject_new` refuses the newest data once the store is full during a long outage.
- Duplicates after `Timeout` and after a crash between PUBACK and the store acknowledge.
- `permanent_dropped` also counts messages dropped at the attempt cap that the broker may in fact
  have received; points lost in memory on a crash are not counted.
- MemoryOnly (store failing): no FIFO with respect to the stored backlog, one attempt per live
  point, and the replay pause does not apply.
- Third-party data races reported by ThreadSanitizer inside Paho MQTT C 1.3.16 and a lock-order
  report inside open62541 1.4.21, suppressed narrowly in `scripts/ci/tsan-suppressions.txt`; none
  involves gateway code.
- Tuning knobs of store-and-forward (batch sizes, intervals, attempt cap, pause threshold) are not
  configurable from YAML.

Details: [docs/MVP3_STORE_AND_FORWARD_DESIGN.md](docs/MVP3_STORE_AND_FORWARD_DESIGN.md) §7.4-7.5.

## Validation

Before the merge (audit 3.6), locally on Ubuntu 24.04 (WSL 2) and in GitHub Actions on the
final commit of pull request #3 (13 jobs):

| Check | Result |
|---|---|
| clang-format-18, `git diff --check` | clean |
| clang-tidy-18, every project file including the benchmark (warnings are errors) | 0 diagnostics |
| GCC 13 and Clang 18, Debug and Release, `-Werror` | 0 warnings; CTest 545/545 each, 0 skipped (integration tests against real Mosquitto and the OPC UA simulator required) |
| AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer | 545/545, 0 reports |
| ThreadSanitizer (third-party suppressions only) | 545/545, 0 unsuppressed reports |
| Python tests of the OPC UA and Modbus simulators | 53/53 and 42/42 |
| Compose smoke tests MVP 1, MVP 2, MVP 3 | pass |

The intermittent end-to-end failure seen during the performance audit
(`GatewayEndToEnd.StoreAndForwardBridgesABrokerOutageWithoutLossOrReordering`, 2 019 ms against
a 2 s limit on source-timestamp gaps) was investigated: the limit measured the simulator and OPC
UA sampling, which stall for up to about a second independently of MQTT, not a gateway loss. The
test now counts losses directly; it detects a single dropped message and passed 70 consecutive
runs, 50 of them under CPU load (details in
[docs/MVP3_STORE_AND_FORWARD_DESIGN.md](docs/MVP3_STORE_AND_FORWARD_DESIGN.md), step 6).
