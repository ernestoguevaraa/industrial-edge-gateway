# Industrial Edge Gateway

[![CI](https://github.com/ernestoguevaraa/industrial-edge-gateway/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/ernestoguevaraa/industrial-edge-gateway/actions/workflows/ci.yml)

A **C++20 Industrial IoT edge gateway** that connects OPC UA servers and Modbus TCP devices to MQTT 5 using a normalized telemetry model.

**Status: v0.3.0 (MVP 3), an experimental pre-release:** optional SQLite store-and-forward on
top of v0.2.0 (MVP 2: OPC UA and Modbus TCP acquisition into one MQTT pipeline) and v0.1.0
(MVP 1). Published as a GitHub pre-release, not a stable release: an experimental reference
implementation, not a production-ready product (no authentication or TLS). See
[RELEASE_NOTES_v0.3.0.md](RELEASE_NOTES_v0.3.0.md),
[RELEASE_NOTES_v0.2.0.md](RELEASE_NOTES_v0.2.0.md) and [CHANGELOG.md](CHANGELOG.md).

MVP 1 demonstrates a realistic OT-to-IT data path:

```text
Industrial Plant Simulator
        |
      OPC UA
        |
        v
C++20 Industrial Edge Gateway
  - open62541 OPC UA client
  - telemetry normalization
  - bounded in-memory queue
  - Eclipse Paho MQTT client
  - configuration, structured logging
        |
      MQTT 5
        |
        v
Eclipse Mosquitto
```

## Why this project exists

Industrial integration software must do more than move bytes between protocols. It must preserve timestamps, data quality, asset context, configuration, observability, and predictable behavior during failures.

This repository is intended as a portfolio-grade implementation of those concerns.

## MVP 1

MVP 1 intentionally focuses on one complete vertical slice:

- Simulated industrial OPC UA server (deterministic Python plant simulator)
- C++20 gateway
- OPC UA subscriptions using `open62541`, preserving source timestamps and quality
- Protocol-independent telemetry model
- MQTT 5 publication (QoS 1, retain false) using Eclipse Paho
- Automatic reconnect to the OPC UA server and the MQTT broker
- Bounded in-memory queue (best-effort buffering of short MQTT outages, not persistence)
- Validated YAML configuration
- Structured `key=value` logging
- Docker Compose demo
- Unit, integration and end-to-end tests
- GitHub Actions build/test workflow

Not included in MVP 1:

- Modbus TCP
- Store-and-forward
- SQLite persistence
- Sparkplug B
- ISA-95 hierarchy beyond basic asset identifiers
- TLS/mTLS
- Grafana / InfluxDB / Prometheus

See [Roadmap](#roadmap).

## MVP 2

MVP 2 adds Modbus TCP as a second acquisition protocol without changing the MQTT output:

- Common, protocol-neutral acquisition API (`IAcquisitionSource`); OPC UA and each Modbus TCP
  device are sources of the same runtime, keyed by `(source_id, item_id)`
- Modbus TCP polling on libmodbus 3.1.10: coils, discrete inputs, holding and input registers;
  `bool`, `uint16`, `int16`, `uint32`, `int32`, `float32` with explicit word order and scaling
- OPC UA-only, Modbus-only and mixed configurations (backward compatible with the v0.1.0 YAML)
- Reconnection with bounded exponential backoff, per-source logs and diagnostics
- Deterministic Modbus TCP simulator and a mixed Docker Compose demo (`compose.mvp2.yaml`)

Still not included in MVP 2: Modbus RTU and writes, store-and-forward, TLS/mTLS, Sparkplug B,
metrics.

## MVP 3 (v0.3.0, experimental pre-release)

MVP 3 adds optional store-and-forward (`persistence:` in the YAML configuration, disabled by
default):

- While the MQTT broker is unreachable, or a publish fails in a retryable way, telemetry is kept
  in a local SQLite file and published later, oldest first, byte-identical (same topic, same JSON,
  original timestamps); the backlog survives gateway restarts
- At-least-once delivery: a stored message is deleted only after its PUBACK
- Bounded by message count and bytes (drop oldest or reject new); selectable fsync level
- Retries with backoff, an attempt cap, and a replay pause after consecutive permanent broker
  rejections (so a broker misconfiguration cannot wipe the backlog)
- A store error never stops the gateway (it continues without the store and retries it); an
  unusable store file is moved aside at startup
- New counters and log events (`stored`, `replayed`, `backlog_messages`,
  `event=store_forward_enter` / `exit`, ...) and a Compose demo (`compose.persistence.yaml`)

Without `persistence`, behavior, stats and logs are identical to MVP 2. Consumers must tolerate
duplicates (at-least-once); the replay publishes one message at a time, so a large backlog takes
time to drain and live data waits behind it. Release notes:
[RELEASE_NOTES_v0.3.0.md](RELEASE_NOTES_v0.3.0.md); design:
[docs/MVP3_STORE_AND_FORWARD_DESIGN.md](docs/MVP3_STORE_AND_FORWARD_DESIGN.md); operation and
sizing: [docs/RUNBOOK.md](docs/RUNBOOK.md#18-mvp-3-store-and-forward-sqlite-persistence);
measurements on a development laptop (not guarantees):
[docs/MVP3_PERFORMANCE.md](docs/MVP3_PERFORMANCE.md).

## Example telemetry

Captured from the demo (topic `industrial/site01/line01/oven01/temperature`):

```json
{
  "asset": "site01.line01.oven01",
  "tag": "temperature",
  "value": 648.9,
  "unit": "degC",
  "quality": "GOOD",
  "source_timestamp": "2026-10-18T01:42:53.585Z",
  "edge_timestamp": "2026-10-18T01:42:54.395Z",
  "protocol": "opcua"
}
```

`source_timestamp` comes from the OPC UA server; `edge_timestamp` is taken when the gateway
receives the update. `quality` is `GOOD`, `UNCERTAIN` or `BAD`, passed through unchanged.

## Quick start

Requires Docker with the Compose plugin. Run from the repository root:

```bash
docker compose up --build -d --wait
docker compose exec mosquitto mosquitto_sub -t 'industrial/#' -v
```

The first build compiles the gateway and its dependencies and takes several minutes; later
builds reuse the build cache. The subscriber runs inside the broker container, so no MQTT client
is needed on the host (with `mosquitto-clients` installed you can also run
`mosquitto_sub -h localhost -p 1883 -t 'industrial/#' -v`).

Example output, captured from the demo:

```text
industrial/site01/line01/press01/pressure {"asset":"site01.line01.press01","tag":"pressure","value":179.64,"unit":"bar","quality":"GOOD","source_timestamp":"2026-10-18T01:42:53.585Z","edge_timestamp":"2026-10-18T01:42:54.395Z","protocol":"opcua"}
industrial/site01/line01/oven01/temperature {"asset":"site01.line01.oven01","tag":"temperature","value":648.9,"unit":"degC","quality":"GOOD","source_timestamp":"2026-10-18T01:42:53.585Z","edge_timestamp":"2026-10-18T01:42:54.395Z","protocol":"opcua"}
industrial/site01/line01/press01/production_count {"asset":"site01.line01.press01","tag":"production_count","value":18,"unit":"units","quality":"GOOD","source_timestamp":"2026-10-18T01:42:55.086Z","edge_timestamp":"2026-10-18T01:42:55.395Z","protocol":"opcua"}
```

Values change frequently for pressure, temperature and cycle time; production counters and
machine states only change when the simulated equipment counts a part or changes state (see
[docs/RUNBOOK.md](docs/RUNBOOK.md#5-verify-mqtt-output)).

### MVP 2 mixed demo (OPC UA + Modbus TCP)

`compose.mvp2.yaml` adds a deterministic Modbus TCP compressor simulator
([modbus-simulator/](modbus-simulator/README.md)) and runs the gateway with
[configs/gateway.mixed.example.yaml](configs/gateway.mixed.example.yaml): the seven OPC UA topics
above plus eleven Modbus topics under `industrial/site01/line01/compressor01/`, through the same
broker. It uses the same host ports as the MVP 1 demo, so stop one before starting the other.

```bash
docker compose down                                  # if the MVP 1 demo is running
docker compose -f compose.mvp2.yaml up --build -d --wait
docker compose -f compose.mvp2.yaml exec mosquitto mosquitto_sub -t 'industrial/#' -v
docker compose -f compose.mvp2.yaml exec mosquitto \
    mosquitto_sub -t 'industrial/site01/line01/compressor01/#' -v   # Modbus points only
docker compose -f compose.mvp2.yaml down
```

Example output, captured from the demo:

```text
industrial/site01/line01/compressor01/outlet_pressure {"asset":"site01.line01.compressor01","tag":"outlet_pressure","value":74.5,"unit":"bar","quality":"GOOD","source_timestamp":null,"edge_timestamp":"2026-11-09T19:23:21.732Z","protocol":"modbus_tcp"}
industrial/site01/line01/compressor01/running_time {"asset":"site01.line01.compressor01","tag":"running_time","value":100009,"unit":"s","quality":"GOOD","source_timestamp":null,"edge_timestamp":"2026-11-09T19:23:21.732Z","protocol":"modbus_tcp"}
industrial/site01/line01/oven01/temperature {"asset":"site01.line01.oven01","tag":"temperature","value":65.0,"unit":"degC","quality":"GOOD","source_timestamp":"2026-11-09T19:23:20.796Z","edge_timestamp":"2026-11-09T19:23:21.743Z","protocol":"opcua"}
```

Modbus points carry `"protocol": "modbus_tcp"` and `"source_timestamp": null` (Modbus has no
sample timestamps); they are polled every second, so they arrive continuously. See
[docs/RUNBOOK.md](docs/RUNBOOK.md#17-mvp-2-mixed-demo-opc-ua--modbus-tcp).

### MVP 3 store-and-forward demo

`compose.persistence.yaml` runs the MVP 1 demo with
[configs/gateway.persistence.example.yaml](configs/gateway.persistence.example.yaml) and keeps the
message store in a named volume. Stop the broker to see telemetry being stored, start it again to
see the backlog published first:

```bash
docker compose -f compose.persistence.yaml up --build -d --wait
docker compose -f compose.persistence.yaml stop mosquitto
sleep 30                                                # telemetry goes to the store
docker compose -f compose.persistence.yaml start mosquitto
docker compose -f compose.persistence.yaml logs edge-gateway | grep store_forward
docker compose -f compose.persistence.yaml down        # add -v to delete the backlog
```

See [docs/RUNBOOK.md](docs/RUNBOOK.md#18-mvp-3-store-and-forward-sqlite-persistence).

> The demos are development environments, **not production security configurations**:
> anonymous MQTT without TLS, OPC UA with security mode None, and Modbus TCP, which is plaintext
> and unauthenticated by design. Host ports are bound to 127.0.0.1 only.

```bash
docker compose logs -f edge-gateway   # gateway logs
docker compose down                   # stop and remove the demo
```

The Compose stack is a reproducible reference/demo environment: anonymous MQTT, no TLS, no
persistence (except `compose.persistence.yaml`), ports published on 127.0.0.1 only. It is not a
hardened production deployment.
See [docs/RUNBOOK.md](docs/RUNBOOK.md) for verification, failure tests and troubleshooting.

### MVP 4 FINS/UDP demo (in progress, unreleased)

`compose.fins.yaml` runs the gateway with
[configs/gateway.fins.demo.yaml](configs/gateway.fins.demo.yaml) against a deterministic Omron
FINS/UDP PLC simulator ([fins-simulator/](fins-simulator/README.md)): ten DM points of a
simulated press under `industrial/site01/line01/press03/`, read with Memory Area Read (`01 01`)
only. The simulator can inject faults (end codes, lost, late, duplicated or misrouted responses,
malformed responses, NaN values) without a restart. It uses the same MQTT host port as the other
demos.

```bash
docker compose -f compose.fins.yaml up --build -d --wait
docker compose -f compose.fins.yaml exec mosquitto mosquitto_sub -t 'industrial/#' -v
docker compose -f compose.fins.yaml cp fins-simulator/scenarios/end-codes.json \
    fins-simulator:/etc/fins-simulator/scenarios/none.json       # inject FINS end codes ...
docker compose -f compose.fins.yaml kill -s HUP fins-simulator     # ... without a restart
docker compose -f compose.fins.yaml logs edge-gateway | grep -E 'fins_udp|no_value'
docker compose -f compose.fins.yaml down
```

Example output, captured from a local run of the gateway with this configuration against the
simulator:

```text
industrial/site01/line01/press03/pressure {"asset":"site01.line01.press03","tag":"pressure","value":150.5,"unit":"bar","quality":"GOOD","source_timestamp":null,"edge_timestamp":"2026-12-03T15:32:52.007Z","protocol":"fins_udp"}
industrial/site01/line01/press03/production_count {"asset":"site01.line01.press03","tag":"production_count","value":65531,"unit":"units","quality":"GOOD","source_timestamp":null,"edge_timestamp":"2026-12-03T15:32:52.007Z","protocol":"fins_udp"}
industrial/site01/line01/press03/ram_position {"asset":"site01.line01.press03","tag":"ram_position","value":-117500,"unit":"um","quality":"GOOD","source_timestamp":null,"edge_timestamp":"2026-12-03T15:32:52.007Z","protocol":"fins_udp"}
```

FINS points carry `"protocol": "fins_udp"` and `"source_timestamp": null`. The simulator is a
test tool built from the project's protocol notes, not evidence of interoperability with a real
PLC. See [docs/RUNBOOK.md](docs/RUNBOOK.md#19-mvp-4-finsudp-demo-and-simulator).

## Testing

GitHub Actions builds with GCC and Clang (Debug and Release, warnings as errors) and runs:

- unit tests;
- integration tests against the real Python simulator and a real Mosquitto broker;
- end-to-end tests of the gateway executable, including store-and-forward across a broker
  outage and a gateway restart;
- the Compose demo smoke test, which also restarts Mosquitto and the simulator and checks that
  the running gateway reconnects and resumes publishing;
- the MVP 2 mixed Compose smoke test (`scripts/compose-mvp2-smoke-test.sh`): OPC UA and Modbus
  topics, protocols, values and types, a Modbus-only restart without OPC UA interruption, a
  Mosquitto restart and a clean SIGTERM shutdown;
- the MVP 3 store-and-forward Compose smoke test (`scripts/compose-mvp3-smoke-test.sh`): a
  broker outage stored in the SQLite volume, a gateway recreation during the outage, and a
  replay of every stored message with identical topic and payload, in FIFO order;
- the FINS/UDP process-level test (`scripts/fins/process-integration-test.sh`, also a CTest
  test): the gateway executable, the FINS/UDP PLC simulator and Mosquitto as separate processes,
  with normal telemetry, every fault family of the simulator, a silent PLC, a PLC restart, a
  fixed response port, a wrong node number and a host name that moves to another address;
- the FINS Compose smoke test (`scripts/compose-fins-smoke-test.sh`): payloads and values, an end
  code fault loaded at runtime, a paused (silent) PLC, a simulator recreated with another IP
  address, a Mosquitto restart and clean shutdowns;
- the Modbus and FINS simulators' own tests;
- the complete test suite under AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer
  and under ThreadSanitizer (`scripts/ci/sanitizer-tests.sh`, third-party-only suppressions);
- clang-tidy (warnings are errors), clang-format and the simulator's own tests;
- the shell scripts: executable bits of everything called by path, and shellcheck.

## Roadmap

Implemented: OPC UA → MQTT (v0.1.0, MVP 1), Modbus TCP acquisition (v0.2.0, MVP 2; see
[docs/MVP2_MODBUS_DESIGN.md](docs/MVP2_MODBUS_DESIGN.md)) and SQLite store-and-forward (v0.3.0,
MVP 3, experimental pre-release; see
[docs/MVP3_STORE_AND_FORWARD_DESIGN.md](docs/MVP3_STORE_AND_FORWARD_DESIGN.md)), see
[CHANGELOG.md](CHANGELOG.md). In progress (unreleased): read-only Omron FINS/UDP acquisition of
DM words ([docs/MVP4_FINS_DESIGN.md](docs/MVP4_FINS_DESIGN.md),
`configs/gateway.fins.example.yaml`). Planned, not implemented: metrics and observability (MVP 4),
ISA-95 asset modeling, TLS/mTLS and Sparkplug B. See
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#8-planned-evolution-not-implemented).

## Engineering goals

- Modern C++20
- Clear ownership and lifecycle
- Protocol adapters isolated from the domain model
- Reproducible local environment
- Testable behavior
- Industrially credible telemetry semantics
- Documentation of architecture decisions

See:

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- [docs/RUNBOOK.md](docs/RUNBOOK.md) (demo operation, smoke test, troubleshooting,
  store-and-forward)
- [docs/MVP3_STORE_AND_FORWARD_DESIGN.md](docs/MVP3_STORE_AND_FORWARD_DESIGN.md) (MVP 3 design and
  decisions)
- [docs/MVP3_PERFORMANCE.md](docs/MVP3_PERFORMANCE.md) (MVP 3 performance and capacity
  measurements, benchmarks)
- [docs/ISSUES.md](docs/ISSUES.md) (MVP 1 backlog and status)
- [docs/adr/](docs/adr/) (architecture decision records)
- [docs/references/](docs/references/README.md) (protocol specifications and verified implementation notes; FINS/UDP reference for planned MVP 4)
- [CHANGELOG.md](CHANGELOG.md)
- [CONTRIBUTING.md](CONTRIBUTING.md)

## License

Copyright 2026 Ernesto Guevara. Licensed under the Apache License 2.0; see [LICENSE](LICENSE).
Third-party components and their licenses are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
