# Changelog

## Unreleased — MVP 4 (in progress): Omron FINS/UDP, read-only

Design, status and validation: [docs/MVP4_FINS_DESIGN.md](docs/MVP4_FINS_DESIGN.md).

### Added

- Step 1: read-only Omron FINS/UDP client library. Defaults decided for CJ2: at most 999 words per
  read and 32,768 DM words (D00000–D32767), lower limits configurable. `gateway_fins_protocol`:
  10-byte FINS header, Memory Area Read (`01 01`) request for DM words (`0x82`) — the only command
  that can be encoded — request validation (count, per-read limit, DM area, 16-bit overflow) and
  response classification (sender, ICF response bit, reversed route, SID, command echo, raw
  two-byte end code, exact length). `gateway_fins_udp`: `FinsUdpClient` over POSIX UDP (default
  port 9600), configurable source and destination FINS addresses, per-request timeout, new SID per
  request, draining of late or duplicate responses. No third-party dependency.
- Step 2: DM value decoders (`ieg/fins/dm_decoder.hpp`): `bool` (one bit of a DM word),
  `uint16`, `int16`, `uint32`, `int32`, `float32` with a required explicit word order
  (`high_word_first` | `low_word_first`) and optional scale, with the Modbus decoder's value
  conventions; NaN/infinity and non-finite scaled values are rejected; point options and DM range
  are validated at configuration time. Retry/backoff policy (`ieg/fins/retry_policy.hpp`):
  failure classes and actions per error kind, bounded immediate retries (default: one, only after
  a timeout, 100 ms pause, new SID per attempt), no end code retried unless an operator rule
  (`{mask, value}`) lists it, cross-cycle backoff after consecutive failed cycles (default: after 3,
  1 s doubling up to 60 s, never faster than the poll interval), and an interruptible retrying
  read. Every nonzero end code remains a failed read with the raw 16-bit code kept.
- Step 3: `OmronFinsSource` (`ieg/fins/omron_fins_source.hpp`, target `gateway_fins_source`), an
  `IAcquisitionSource` for one PLC.
  Groups the requested DM points into Memory Area Read blocks (contiguous/overlapping words,
  optional `max_gap_words`, at most `max_words_per_read`), polls them on a fixed grid on one
  worker thread, applies the retry policy per block, reports Good values or Bad updates without
  value (`native_status` = raw end code for PLC-reported failures; diagnostics such as `timeout`,
  `fins_end_code_0x1234`, `decode_non_finite_value`), ends a cycle when the PLC does not answer,
  reopens the client after socket failures, backs off after consecutive failed cycles, and
  reports Connecting/Connected/Disconnected transitions (Connected = the PLC answered).
- Step 4: **`fins:` configuration section and runtime integration.** Each `fins.devices` entry
  (`source_id`, `host`, `port`, `local_port`, `plc`/`gateway` FINS node addresses, timing, DM
  limits, `max_gap_words`, `retry`, `points` with `dm_address`, `type`, `word_order`, `bit`,
  `scale`) becomes one `OmronFinsSource`; configurations may combine OPC UA, Modbus TCP and FINS
  in any way (at least one source). Published points carry `"protocol": "fins_udp"` and no source
  timestamp; failed reads are counted per item with the raw end code as `last_status`. Example:
  `configs/gateway.fins.example.yaml`; troubleshooting: `docs/RUNBOOK.md`. Existing configurations
  are unaffected.
- Step 5: **FINS/UDP PLC simulator, Compose demo and process-level tests.** `fins-simulator/`:
  a Python standard-library FINS/UDP server answering Memory Area Read (`01 01`) of DM words like a
  CJ2 Ethernet port (read-only: every other command gets an end code and never changes memory),
  with a deterministic press model (D29001..D29013, every gateway data type, both word orders),
  configurable PLC address, DM limits and fixed response port, JSON fault scenarios reloadable
  with SIGHUP (lost, late, duplicated, misrouted, malformed responses, end codes, memory
  overrides, frozen values), a read-only probe and a FINS health check; 205 pytest tests.
  `compose.fins.yaml` with `configs/gateway.fins.demo.yaml` and its smoke test
  (`scripts/compose-fins-smoke-test.sh`). `scripts/fins/process-integration-test.sh` (CTest
  `fins_process_integration`): the gateway executable, the simulator and Mosquitto as separate
  processes, covering normal telemetry, every fault family, silent PLC, PLC restart, fixed
  response port, wrong node and a host name that moves to another address. CI: jobs
  `fins-simulator` and `compose-demo-fins`; `mosquitto-clients` in the build and sanitizer jobs.
  Findings: docs/MVP4_FINS_DESIGN.md §14.
- Standalone build of the FINS module without FetchContent or third-party packages
  (`standalone/fins/`, `scripts/fins/standalone-check.sh`, optionally with no network at all via
  `scripts/fins/offline-exec.sh`); the module is also part of the main build and its CTest suite
  (label `fins`, including an include-whitelist dependency guard).
- CI job `scripts`: every script under `scripts/` and `bench/` with a shebang must be committed
  executable, all tracked shell scripts pass shellcheck (warning level), and actionlint checks
  the workflow. The FINS process-level test uploads its logs when a build or sanitizer job
  fails. The `fins-simulator` job has a time limit and stops waiting for the image's health
  check as soon as the container is no longer running.

### Fixed

- FINS simulator: Docker's health probes went through the fault rules, so they consumed a
  scenario (e.g. all ten faults of `misrouted.json` during `docker compose up --wait`, before the
  gateway started) and could fail because of it. Requests of the health check node
  (`FINS_SIM_HEALTHCHECK_NODE`, automatically 254) are now never faulted and not counted by the
  rules.
- FINS process-level test: the address-change phase no longer needs user namespaces (which
  Ubuntu 24.04 may restrict, turning the phase into a skip in CI); it resolves the PLC's name
  through a test-only `LD_PRELOAD` library and always runs.
- FINS Compose smoke test: the simulator's logs from before its recreation are kept and checked
  too, and the placeholder container is removed when the test fails.
- FINS: a PLC whose host name starts pointing to another address while the gateway runs (a
  replaced device, a recreated container) was polled at the old address indefinitely, because
  the name was resolved only when the socket was opened (at start and after socket errors).
  `OmronFinsSource` now reopens the client, resolving the name again, before every poll once
  three consecutive polls got no answer (`FinsSourceOptions::reopen_after_unanswered_cycles`;
  end codes and malformed responses are answers and never cause a reopen).
- Scripts called by path (CI steps, `sanitizer-tests.sh`, `standalone-check.sh --offline`, the
  benchmarks) lacked the executable bit and failed with exit code 126.
- `scripts/compose-smoke-test.sh`: a payload mismatch crashed the validator with a Python
  `KeyError`/`NameError` (shell quoting) instead of reporting the mismatch.

## v0.3.0 — MVP 3: SQLite store-and-forward (experimental pre-release)

Release notes and upgrade guide: [RELEASE_NOTES_v0.3.0.md](RELEASE_NOTES_v0.3.0.md). Design,
decisions and tests: [docs/MVP3_STORE_AND_FORWARD_DESIGN.md](docs/MVP3_STORE_AND_FORWARD_DESIGN.md);
operation: [docs/RUNBOOK.md](docs/RUNBOOK.md) section 18; measurements:
[docs/MVP3_PERFORMANCE.md](docs/MVP3_PERFORMANCE.md).

### Added

- **Store-and-forward** (optional, `persistence:` YAML section, disabled by default). While the
  MQTT broker is unreachable, or a publish fails in a retryable way, telemetry is written to a
  local SQLite file and published later, oldest first and byte-identical (same topic, JSON and
  timestamps), also after a gateway restart. New points are published only after the backlog
  (strict FIFO). At-least-once: a stored message is deleted only after `Delivered`. Store writes
  are batched (up to 500 points, at most about one write per second during an outage);
  acknowledges are batched (up to 100 delivered messages).
- Retryable publish failures are retried with backoff (500 ms up to 30 s, reset by a new
  connection). A stored message is dropped after 10 failed attempts that reached the broker
  (`Timeout`, retryable rejection); `NotConnected`/`Unavailable` do not count. Permanent failures
  drop the message; 10 consecutive permanent broker rejections pause the replay instead (retried
  every 30 s, nothing dropped while paused).
- Store errors at run time (disk full, I/O) never stop the gateway: it continues without the store
  (MVP 2 behavior) and retries it with backoff (1 s up to 60 s). At startup a corrupt or foreign
  store file (or one of a newer schema version) is moved aside to
  `<path>.quarantined-<timestamp>` and replaced by an empty store; any other open failure (missing
  directory, permissions, file held by another instance) is a startup error (exit code 2).
- At shutdown, points that were not delivered within the drain timeout are written to the store
  instead of being dropped.
- **Persistent message store** (`ieg::persistence::SqliteMessageStore`, target
  `gateway_persistence`) behind the new `IMessageStore` interface: a bounded FIFO of outgoing
  messages (topic + payload) in a local SQLite file (`pending_messages` table; ids give the FIFO
  order and are never reused). Enqueue, batch enqueue (one transaction, same outcome as the single
  enqueues, all or nothing on a write error), peek (with a resume point), acknowledge, per-message
  attempt counter, message and byte limits with `DropOldest`/`RejectNew` overflow policies, WAL
  journal with selectable `synchronous` level, recovery of the backlog after restart or crash,
  integrity check, schema versioning, an exclusive file lock and `quarantine_store_file()`.
- Configuration: `persistence.enabled` (unquoted boolean), `path` (required when enabled),
  `max_messages` (1–100000000, default 100000), `max_bytes` (1 KiB–1 TiB, default 64 MiB),
  `overflow` (`drop_oldest` | `reject_new`) and `sync` (`full` | `normal`); every key is validated
  even when disabled. Example: `configs/gateway.persistence.example.yaml`.
- Observability: `RuntimeStats` gains `stored`, `replayed`, `store_evicted`, `store_rejected`,
  `store_errors`, `permanent_dropped`, `memory_only_dropped`, `backlog_messages` and
  `backlog_bytes`; with persistence,
  the summary line adds them and `mode=direct|store_forward|paused|memory_only`, `event=started`
  adds `persistence=enabled backlog_messages=N`, `event=stopped` adds `stored`, `replayed`,
  `permanent_dropped`, `memory_only_dropped` and `backlog_messages`, and new events report the store and the
  store-and-forward transitions (`store_opened`, `store_quarantined`, `store_forward_enter`,
  `store_forward_exit`, `store_error`, `store_recovered`, `store_full`, `store_rejected`,
  `replay_paused`, `replay_resumed`, `message_dropped`, `shutdown_not_stored`).
- Demo: `compose.persistence.yaml` (MVP 1 demo with persistence and a named volume for the store).
- Tests: runtime store-and-forward unit tests with a scriptable publisher and a fault-injecting
  store, factory tests, batch-enqueue and quarantine tests, configuration tests, Mosquitto tests of
  `publish_encoded()`, and end-to-end tests across a broker outage (through a TCP proxy) and a
  gateway restart.
- Build prerequisite: `libsqlite3-dev` (SQLite >= 3.35, checked by CMake).
- CI: AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer and ThreadSanitizer jobs over
  the complete test suite (`scripts/ci/sanitizer-tests.sh`, reproducible locally; TSan
  suppressions for third-party reports only, each justified in
  `scripts/ci/tsan-suppressions.txt`); the Compose smoke test of the persistence demo
  (`scripts/compose-mvp3-smoke-test.sh`, job `compose-demo-mvp3`), which checks the SQLite store
  itself across a broker outage and a gateway recreation; a CTest timeout (120 s per test) and job
  timeouts.
- Benchmarks of the store-and-forward path (`-DGATEWAY_BUILD_BENCHMARKS=ON`, off by default; not
  run by CTest or CI): `gateway/bench/store_bench.cpp`, `bench/run-store-bench.sh`,
  `bench/e2e-replay.sh`, `bench/report.py`; results in `docs/MVP3_PERFORMANCE.md`, sizing in
  RUNBOOK 18.2a.

### Changed

- `ITelemetryPublisher` gains `encode(point)` (destination and payload, or an error) and
  `publish_encoded(destination, payload)`; `publish(point)` is specified as both together
  ([ADR-004](docs/adr/004-publish-pre-encoded-messages.md)). Source-incompatible for other
  implementations of the interface. `MqttPublisher` validates pre-encoded topic names.
- `GatewayRuntime` has a constructor that takes an `IMessageStore`; `make_gateway_runtime()`
  opens the store from the configuration. `RuntimeOptions` gains `store_forward` (batch sizes,
  intervals, backoff, attempt cap and pause threshold; not configurable from YAML).
- The gateway executable links SQLite (shared), also when persistence is disabled. The runtime
  image installs `libsqlite3-0` and provides `/var/lib/ieg` for the `gateway` user (created with an
  explicit user group).
- Without `persistence`, runtime behavior, stats values and log lines are unchanged.
- CI: clang-tidy warnings in project code are errors (`WarningsAsErrors: '*'`); the integration
  tests fail instead of skipping when `IEG_MOSQUITTO` or `IEG_SIMULATOR_PYTHON` is missing and
  `IEG_REQUIRE_INTEGRATION=1` (set in CI, checked by `scripts/ci/check-integration-prereqs.sh`).
- Tests: helper processes of the integration tests (simulator, broker, gateway) are killed with
  their test process (`PR_SET_PDEATHSIG`) instead of outliving a crashed test.
- `GatewayEndToEnd.StoreAndForwardBridgesABrokerOutageWithoutLossOrReordering` checks for loss by
  counting (every point the gateway acquired reached the subscriber or the store) instead of a
  2-second limit on gaps between source timestamps, which measured the simulator and OPC UA
  sampling and failed intermittently (2 019 ms once) without any loss.

### Fixed during the release audits

- The end-to-end tests' TCP proxy read past its poll array for a connection accepted in the same
  poll round (found by AddressSanitizer; could stall the proxy and the outage tests).
- Intermittent test failures from reading runtime counters before the consumer had counted the
  observed publish, and from a log assertion that depended on how a slow test split its points
  into store batches.

## v0.2.0 — MVP 2: Modbus TCP acquisition

Release notes and upgrade guide: [RELEASE_NOTES_v0.2.0.md](RELEASE_NOTES_v0.2.0.md).

### Added

- **Modbus TCP acquisition in the gateway**: OPC UA-only, Modbus-only and mixed deployments with
  any number of Modbus TCP devices, all publishing through the same MQTT pipeline. Each device is
  a `ModbusTcpSource` with its own worker thread; Modbus points publish `"protocol": "modbus_tcp"`
  and `"source_timestamp": null`. OPC UA topics and payloads are unchanged from MVP 1.
- **Reproducible mixed demo**: `compose.mvp2.yaml` (MVP 1 services reused via `extends`, plus a
  Modbus TCP simulator) runs the gateway with `configs/gateway.mixed.example.yaml`.
  `modbus-simulator/` is a deterministic Modbus TCP compressor (Python standard library only, own
  image, never part of the gateway image): coils, discrete inputs, holding and input registers
  with uint16, int16, uint32, int32 and float32 in both word orders, documented values and
  periodic changes, real-read health check and clean SIGTERM shutdown.
  `scripts/compose-mvp2-smoke-test.sh` (CI job `compose-demo-mvp2`) checks topics, protocols,
  values and types of both sources, a Modbus-only restart without OPC UA interruption, a Mosquitto
  restart and a clean SIGTERM shutdown; CI also runs the Modbus simulator tests. The MVP 1 demo
  (`compose.yaml`) and its smoke test are unchanged.

### Changed

- `GatewayRuntime` consumes the SDK-neutral `ieg::acquisition::IAcquisitionSource` instead of
  `IOpcUaClient`; `make_gateway_runtime()` wraps `Open62541Client` in the new `OpcUaSource`
  bridge. YAML configuration, MQTT topics and payloads, quality, timestamps, queueing and
  shutdown behavior are unchanged.
- `acquisition::Update` carries the raw protocol status as `native_status` (an integer) instead
  of a decimal string; `ItemDiagnostics` reports `source_id`, `locator` and a protocol-neutral
  `last_no_value_status`.
- `GatewayRuntime` owns several acquisition sources keyed by `(source_id, item_id)` (OPC UA keeps
  its MVP 1 item IDs); `make_gateway_runtime()` builds the OPC UA source and one Modbus source per
  device. Sources start after the publisher; a partial start failure stops every attempted
  source; shutdown stops all sources concurrently before the queue closes. Updates from unknown
  sources are never published (`RuntimeStats::unknown_source`). `validate_for_mvp1()` is renamed
  `validate_runtime_config()` and only enforces MQTT QoS 1.
- Logs: `event=started sources=<n> ...` plus `event=source_started` per source;
  `event=connection_state component=<protocol> source_id=<id> target=...` per source
  (`component=opcua`/`component=mqtt` keep their form); `event=no_value_updates` carries
  `source_id` and `diagnostic` (OPC UA keeps `node_id`). `ItemDiagnostics` adds `protocol` and
  `last_no_value_diagnostic`.
- The gateway executable links libmodbus (shared); the runtime image installs `libmodbus5`.
- Configuration: `opcua` and `assets` are optional when Modbus TCP devices are configured under
  the new optional `modbus.devices` section (source ID, host, port, unit ID, poll interval,
  timeout and points with table, zero-based offset, type, word order and scale). The loader
  validates unique source IDs, global `(asset, tag)` uniqueness, address ranges and widths,
  table/type combinations, finite non-zero scales, intervals and timeouts, and rejects
  configurations without any source. `GatewayConfig::opcua` is now `std::optional`.
- Transport-independent Modbus data decoder (`ieg::modbus::decode`, target
  `gateway_modbus_decoder`): bool from coils/discrete inputs, uint16/int16, uint32/int32 and
  float32 with explicit word order, optional scale, and an explicit `DecodeResult`/`DecodeError`
  policy (insufficient data, table/type mismatch, invalid word order or scale, non-finite values).
- Modbus TCP client: SDK-neutral `IModbusClient` (connect, read bits/registers into caller
  buffers as `BitBlock`/`RegisterBlock`, close) and `LibModbusClient` on libmodbus 3.1.10 (Ubuntu
  24.04 `libmodbus-dev`, exact version checked by CMake). Single owner thread, no internal threads,
  no retries; typed errors (connection failed/lost, timeout, Modbus exception code, protocol
  error) with the native `errno` or exception code; protocol request limits validated before I/O.
  Build prerequisite: `libmodbus-dev`.
- Modbus TCP acquisition source `ModbusTcpSource` (`IAcquisitionSource` for one device): one
  owner thread per device, sequential requests, read grouping of contiguous points without gaps
  (split into single-point reads after an exception about the request: 0x01, 0x02 or 0x03;
  transient exceptions keep the plan), fixed-rate polling that skips missed
  slots on overrun, bounded exponential reconnect backoff with seedable jitter, interruptible
  waits and a joined, idempotent `stop()`.
- `acquisition::Update::diagnostic`: a stable symbolic reason for Bad updates without a native
  status (e.g. `timeout`, `decode_non_finite_value`); empty for OPC UA.
- `configs/gateway.mixed.example.yaml` is the MVP 2 demo configuration: the seven MVP 1 OPC UA
  nodes plus the Modbus simulator's eleven points (host `modbus-simulator`, port 5020, unit 1).

### Fixed (release audit)

- A transient Modbus exception (e.g. 0x06 busy, 0x0B gateway target failed) on a multi-point
  block no longer splits the read plan permanently; only exceptions about the request (0x01,
  0x02, 0x03) split a block. Before, a short outage of a device behind a Modbus gateway could
  multiply the number of requests per cycle until restart.
- The Modbus reconnect backoff now keeps growing when connections succeed but no read does (a
  device that accepts TCP but never answers); before, it reconnected at the initial delay.
- The runtime stops the publisher even if its `start()` threw after starting threads.
- `ModbusTcpSource::stop()` from a callback (a contract violation) no longer races with the
  thread assignment in `start()`; a non-standard exception from the client factory is reported
  as `client_error` instead of terminating the process.

### Security

- Demo configurations are not production security configurations: anonymous MQTT without TLS,
  OPC UA security mode None, plaintext and unauthenticated Modbus TCP. Host ports bind to
  127.0.0.1; all containers run as non-root users.
- libmodbus 3.1.10 (Ubuntu 24.04) has open CVEs (no fixed release is known for CVE-2023-26793;
  CVE-2024-10918 is fixed upstream in 3.1.11). The gateway
  uses only client read functions: CVE-2024-10918 (`modbus_reply`) and CVE-2024-34244
  (`modbus_write_bits`) are not reachable; CVE-2023-26793 (`read_io_status`) is on the read path
  of coils and discrete inputs and could be triggered by a malicious or compromised Modbus
  device. Only connect to trusted devices on isolated networks (details in the release notes).

## v0.1.0 — MVP 1: OPC UA → MQTT vertical slice

First release of the Industrial Edge Gateway: a C++20 gateway that subscribes to OPC UA data,
normalizes it into a protocol-neutral telemetry model and publishes it as JSON over MQTT 5. It is
a reference implementation, not a production-hardened product.

### Highlights

- **OPC UA client** on open62541 1.4.21: subscribes to the configured nodes, preserves source
  timestamps and raw StatusCodes, maps quality to GOOD/UNCERTAIN/BAD, and reconnects
  automatically with bounded backoff, restoring all monitored items.
- **MQTT 5 publisher** on Eclipse Paho MQTT C 1.3.16: QoS 1, retain false; a point is reported
  delivered only after a successful PUBACK; MQTT 5 reason codes are mapped to retry
  dispositions; automatic reconnect.
- **Gateway runtime**: a bounded in-memory queue decouples OPC UA callbacks from the single
  publishing thread and provides best-effort, in-memory buffering of the most recent points
  during short MQTT outages (oldest dropped first). Bounded SIGINT/SIGTERM shutdown; exit codes
  0 (requested shutdown), 1 (start failure), 2 (configuration error).
- **Validated YAML configuration** with clear startup errors; MVP 1 requires MQTT QoS 1.
- **Deterministic Python OPC UA plant simulator** (asyncua) with a press and a heat-treatment
  oven, scripted machine states and scripted Bad/Uncertain quality windows.
- **One-command demo**: `docker compose up --build -d --wait` runs the simulator, the gateway
  and Eclipse Mosquitto.

### Quality

GitHub Actions builds with GCC and Clang (Debug and Release, warnings as errors) and runs unit
tests, integration tests against the real Python simulator and a real Mosquitto broker,
end-to-end tests of the gateway executable, clang-tidy, clang-format, the simulator tests and a
Compose smoke test. The smoke test also restarts Mosquitto and the simulator and verifies that
the running gateway reconnects and resumes publishing.

### Known limitations (by design for MVP 1)

- No authentication and no TLS; the demo broker accepts anonymous clients.
- No persistence or store-and-forward: queued points are lost on restart and failed publishes
  are not retried.
- A single OPC UA endpoint with a static node configuration.
- MQTT QoS 1 only.
- Built and tested on Linux (Ubuntu 24.04, x86_64).
- Not a production-hardened deployment.

### Planned

Modbus (MVP 2), SQLite store-and-forward (MVP 3), metrics and observability (MVP 4), ISA-95
asset modeling, TLS/mTLS and Sparkplug B. None of these are implemented in v0.1.0.
