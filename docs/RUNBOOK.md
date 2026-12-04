# Runbook — Industrial Edge Gateway (MVP 1–3, MVP 4 in progress)

## 1. Purpose

This runbook describes how to build, start, verify and troubleshoot the MVP 1 environment, the
MVP 2 mixed demo (section 17), store-and-forward (MVP 3, section 18) and the Omron FINS/UDP demo,
simulator and process-level test (MVP 4, in progress, section 19).

MVP 1 data path:

```text
OPC UA Plant Simulator -> C++20 Gateway -> MQTT Broker
```

The Docker Compose stack (`compose.yaml`) is a reproducible reference/demo environment:
anonymous MQTT, no TLS, no persistence, host ports published on `127.0.0.1` only. It is not a
hardened production deployment. The MVP 2 mixed demo (OPC UA + Modbus TCP) is described in
section 17, store-and-forward (MVP 3, `compose.persistence.yaml`) in section 18.

## 2. Prerequisites

To run the demo:

- Docker with the Compose plugin (`docker compose`)

To build and test the gateway locally (section 7):

- Linux or WSL2, CMake ≥ 3.25, GCC or Clang with C++20, Ninja (optional)
- `libmbedtls-dev` (required by the official open62541 amalgamation)
- `libmodbus-dev` (libmodbus 3.1.10, the Ubuntu 24.04 package; Modbus TCP client, MVP 2)
- `libsqlite3-dev` (SQLite ≥ 3.35; Ubuntu 24.04 ships 3.45.1; persistent message store, MVP 3)
- Python 3.12 (simulator) and `mosquitto` (broker binary) for the integration tests

Optional local debugging tools:

- `mosquitto_sub` / `mosquitto_pub` (`mosquitto-clients`)
- an OPC UA browser such as UaExpert

## 3. Clone

```bash
git clone <repository-url>
cd industrial-edge-gateway
```

## 4. Start Complete Demo

In the background, returning once the services are up:

```bash
docker compose up --build -d --wait
```

Or in the foreground with interleaved logs (stop with `Ctrl+C`):

```bash
docker compose up --build
```

The first build compiles the gateway and its dependencies and takes several minutes; later
builds reuse the build cache.

Services:

| Service | Image | Host port | Purpose |
|---|---|---|---|
| `plant-simulator` | `ieg/plant-simulator:mvp1` (built from `simulator/`) | `127.0.0.1:4840` | OPC UA plant simulator |
| `mosquitto` | `eclipse-mosquitto:2.0.22` | `127.0.0.1:1883` | MQTT broker (`docker/mosquitto/mosquitto.conf`) |
| `edge-gateway` | `ieg/edge-gateway:mvp1` (built from `docker/gateway/Dockerfile`) | none | the C++20 gateway, Release build |

Containers reach each other by service name (`opc.tcp://plant-simulator:4840`,
`mosquitto:1883`). The gateway uses `configs/gateway.example.yaml`, mounted read-only.

Startup order: the gateway waits until the simulator and the broker report healthy. This only
avoids connection-failure noise at startup; the gateway reconnects to both on its own (see
sections 10 and 11). If a host port is taken, see section 13. The MVP 2 mixed demo with a Modbus
TCP simulator is described in section 17.

## 5. Verify MQTT Output

Subscribe with the client inside the broker container (no host tools needed):

```bash
docker compose exec mosquitto mosquitto_sub -t 'industrial/#' -v
```

Or from the host, with `mosquitto-clients` installed:

```bash
mosquitto_sub -h localhost -p 1883 -t 'industrial/#' -v
```

Topics follow `industrial/<site>/<line>/<asset>/<tag>`; there are seven:

```text
industrial/site01/line01/press01/state
industrial/site01/line01/press01/pressure
industrial/site01/line01/press01/cycle_time
industrial/site01/line01/press01/production_count
industrial/site01/line01/oven01/state
industrial/site01/line01/oven01/temperature
industrial/site01/line01/oven01/production_count
```

Example output, captured from the demo:

```text
industrial/site01/line01/press01/state {"asset":"site01.line01.press01","tag":"state","value":"STARTING","unit":"","quality":"GOOD","source_timestamp":"2026-10-18T01:41:33.543Z","edge_timestamp":"2026-10-18T01:41:35.354Z","protocol":"opcua"}
industrial/site01/line01/press01/pressure {"asset":"site01.line01.press01","tag":"pressure","value":179.64,"unit":"bar","quality":"GOOD","source_timestamp":"2026-10-18T01:42:53.585Z","edge_timestamp":"2026-10-18T01:42:54.395Z","protocol":"opcua"}
industrial/site01/line01/press01/cycle_time {"asset":"site01.line01.press01","tag":"cycle_time","value":3.935,"unit":"s","quality":"GOOD","source_timestamp":"2026-10-18T01:42:55.086Z","edge_timestamp":"2026-10-18T01:42:55.395Z","protocol":"opcua"}
industrial/site01/line01/oven01/temperature {"asset":"site01.line01.oven01","tag":"temperature","value":648.9,"unit":"degC","quality":"GOOD","source_timestamp":"2026-10-18T01:42:53.585Z","edge_timestamp":"2026-10-18T01:42:54.395Z","protocol":"opcua"}
```

Which topics a subscriber sees depends on when it subscribes. Messages are not retained, and
the simulator only writes a value when it changes:

- When the gateway connects it publishes the current value of all seven tags once. A subscriber
  started immediately after `docker compose up --build -d --wait` usually catches these initial
  values (observed: all seven topics within the first second).
- A subscriber started later sees pressure, temperature and cycle time continuously (about
  every 0.5 s while they change), production counters only when a part is counted, and machine
  states only when the scripted operating scenario changes state (phases last between 5 s and
  2 minutes; see `simulator/README.md`). Observed in a 20 s window about one minute after startup: oven temperature, press
  pressure, cycle time and production count; no state messages, and no oven production count
  while the oven was still heating up.

To see the current value of every tag again, keep a subscriber running and restart the gateway:

```bash
docker compose restart edge-gateway
```

During the simulator's scripted fault windows some updates carry `"quality":"BAD"` or
`"quality":"UNCERTAIN"`; quality is passed through unchanged (see `simulator/README.md`).

## 6. Verify Payload

A valid payload must contain:

```text
asset
tag
value
unit
quality
source_timestamp
edge_timestamp
protocol
```

Example:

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

`source_timestamp` is the simulator's timestamp; `edge_timestamp` is taken when the gateway
receives the update. MQTT messages use QoS 1 and retain=false.

## 7. Build Gateway Locally

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Debug

cmake --build build -j
```

Run the gateway against a configuration with real endpoints (the example configuration uses the
Compose service names):

```bash
./build/gateway/gateway configs/gateway.example.yaml
```

The gateway image (`ieg/edge-gateway:mvp1`) contains the same executable, built in Release mode.
Its default configuration `/etc/ieg/gateway.yaml` is the Compose/demo configuration; a standalone
container needs a configuration with its real OPC UA and MQTT endpoints, for example:

```bash
docker run --rm -v "$PWD/my-gateway.yaml:/etc/ieg/gateway.yaml:ro" ieg/edge-gateway:mvp1
```

## 8. Run Unit Tests

```bash
ctest --test-dir build --output-on-failure
```

The integration tests run when `IEG_SIMULATOR_PYTHON` (a Python with
`simulator/requirements.txt` installed) and `IEG_MOSQUITTO` (path to the `mosquitto` binary) are
set; otherwise they are skipped (CTest lists them as `Skipped` and still succeeds). Set
`IEG_REQUIRE_INTEGRATION=1`, as CI does, to make a missing dependency fail them instead.

## 9. Validate OPC UA Simulator

From the host, the simulator is reachable at:

```text
opc.tcp://localhost:4840
```

Inside the Compose network the gateway uses:

```text
opc.tcp://plant-simulator:4840
```

Optional verification can be performed with an OPC UA browser (security mode None, anonymous).

Expected nodes:

```text
Line01.Press01.State
Line01.Press01.Pressure
Line01.Press01.CycleTime
Line01.Press01.ProductionCount

Line01.Oven01.State
Line01.Oven01.Temperature
Line01.Oven01.ProductionCount
```

## 10. Failure Test — OPC UA Server

Stop the simulator, watch the gateway, then start it again:

```bash
docker compose stop plant-simulator
docker compose logs -f edge-gateway
docker compose start plant-simulator
```

Expected gateway behavior (observed log events, abbreviated):

```text
warning [opcua] event=connection_lost ... reason="secure channel closed" retry_in_ms=500
warning [runtime] event=connection_state component=opcua source_id=opcua-main ... state=Disconnected ...
warning [opcua] event=connect_failed ... reason="BadConnectionRejected" retry_in_ms=1000
info    [opcua] event=connected ... items=7 failed_items=0
info    [runtime] event=connection_state component=opcua source_id=opcua-main ... state=Connected ...
```

The gateway keeps running, retries with exponential backoff (up to 30 s), recreates the session,
subscription and all monitored items after reconnecting, and resumes publishing.

`docker compose restart plant-simulator` exercises the same path.

## 11. Failure Test — MQTT Broker

```bash
docker compose stop mosquitto
docker compose logs -f edge-gateway
docker compose start mosquitto
```

Expected gateway behavior (observed log events, abbreviated):

```text
warning [mqtt] event=connection_lost broker=tcp://mosquitto:1883 reason="connection lost" retry_in_ms=500
warning [runtime] event=connection_state component=mqtt ... state=Disconnected ...
warning [mqtt] event=connect_failed ... retry_in_ms=1000
info    [mqtt] event=connected broker=tcp://mosquitto:1883 client_id=ieg-gateway-01
info    [runtime] event=connection_state component=mqtt ... state=Connected ...
```

Without persistence (the default, as in this demo) the gateway stops taking points from its
in-memory queue while the broker is unreachable, so the most recent points (up to
`runtime.queue_capacity`, default 10000 telemetry points; oldest dropped first) are published
after the reconnect. How long that bridges depends on the telemetry rate. This is best-effort
only:

- Without persistence, telemetry is **not** guaranteed to survive an MQTT outage.
- Queued points are lost if the gateway restarts; a point whose publish fails is not retried.
- For persistent store-and-forward (outages of any length within the store's limits, and
  gateway restarts), enable `persistence` (section 18).

The `event=telemetry_summary` log line reports delivered, dropped and failed counts.

## 12. Logs

Show all services:

```bash
docker compose logs -f
```

Gateway only:

```bash
docker compose logs -f edge-gateway
```

Simulator only (JSON lines):

```bash
docker compose logs -f plant-simulator
```

Mosquitto only:

```bash
docker compose logs -f mosquitto
```

Gateway log lines have the form `<UTC timestamp> <level> [<component>] event=<name> key=value…`.
Set `IEG_LOG_LEVEL` (`trace`, `debug`, `info`, `warn`, `error`) in `compose.yaml` to change the
level. Expected gateway lines after startup:

```text
info [mqtt] event=starting broker=tcp://mosquitto:1883 client_id=ieg-gateway-01
info [opcua] event=starting endpoint=opc.tcp://plant-simulator:4840 items=7
info [runtime] event=started sources=1 mqtt_broker=mosquitto:1883 items=7 queue_capacity_points=10000 drain_timeout_ms=3000
info [runtime] event=source_started source_id=opcua-main protocol=opcua target=opc.tcp://plant-simulator:4840 items=7
info [mqtt] event=connected broker=tcp://mosquitto:1883 client_id=ieg-gateway-01
info [opcua] event=connected endpoint=opc.tcp://plant-simulator:4840 publishing_interval_ms=1000 items=7 failed_items=0
```

Expected warning: `warning [opcua] event=open62541_log message="skip verifying ApplicationURI for
the SecurityPolicy ...#None"` appears with the unsecured MVP 1 connection and does not indicate a
problem. The MQTT library's startup banner is logged at debug level
(`debug [mqtt] event=paho_trace`), visible only with `IEG_LOG_LEVEL=debug`.

## 13. Common Problems

### Host port already in use

`docker compose up` fails with "address already in use" if port 1883 or 4840 is taken on the
host (for example by a system Mosquitto service). Either stop that service or choose other host
ports:

```bash
IEG_MQTT_HOST_PORT=11883 IEG_OPCUA_HOST_PORT=14840 docker compose up --build -d --wait
```

### OPC UA connection refused

Check:

```bash
docker compose ps
docker compose logs plant-simulator
```

Confirm gateway endpoint:

```text
opc.tcp://plant-simulator:4840
```

### No MQTT messages

Check:

```bash
docker compose ps
docker compose logs edge-gateway
docker compose logs mosquitto
```

Then subscribe to everything:

```bash
docker compose exec mosquitto mosquitto_sub -t '#' -v
```

Remember that state and counter topics change rarely (section 5).

### Invalid NodeId

Compare `configs/gateway.example.yaml` against the simulator node definitions. A node that does
not exist on the server is reported in the gateway log (`event=item_create_failed`) and in the
periodic `event=no_value_updates source_id=opcua-main ... node_id=... last_status=0x80340000` line
with its NodeId and status code.

### Gateway exits at startup

```bash
docker compose ps -a
docker compose logs edge-gateway
```

Exit code 2 means the configuration was rejected; every problem is logged
(`event=config_error` or `event=startup_validation_failed`). Likely causes:

- invalid YAML
- missing mandatory configuration
- duplicate asset/tag definition
- unsupported configuration value (e.g. `mqtt.qos` other than 1)
- invalid Modbus device or point settings (see `docs/MVP2_MODBUS_DESIGN.md`)
- invalid `persistence` settings, or a message store that cannot be opened:
  `problem="cannot open the message store: '<path>' (<kind>): ..."`, where `CannotOpen` means a
  missing directory or missing permissions and `Busy` means another gateway instance holds the
  file (section 18)

Exit code 1 means a component failed to start (`event=start_failed`). Configuration failures are
intentionally fatal.

### Modbus TCP device not delivering data

A Modbus device is a source of its own (`source_id` from the configuration). Its connection state
is logged per source, e.g.

```text
warning [runtime] event=connection_state component=modbus_tcp source_id=press-plc target=10.0.0.5:502 state=Disconnected detail="connection_failed: connect failed: Connection refused" transitions=1
info    [runtime] event=connection_state component=modbus_tcp source_id=press-plc target=10.0.0.5:502 state=Connected detail="" transitions=1
```

The source reconnects with exponential backoff (0.5 s up to 30 s, with jitter). Typical details:
`connection_failed: ...` (host/port/firewall), `timeout: ...` (no complete answer within
`timeout_ms`, wrong unit ID on a gateway, overloaded device) and `protocol_error: ...`. Points
that could not be read are not published; they appear in the periodic
`event=no_value_updates source_id=... locator=<asset>/<tag> ... last_status=... diagnostic="..."`
line. `last_status` is a Modbus exception code (e.g. `0x00000002` Illegal Data Address: the
`offset` does not exist on the device; remember offsets are zero-based) and `diagnostic` is
`modbus_exception`, `timeout`, `connection_lost`, `protocol_error` or `decode_<reason>` (e.g.
`decode_non_finite_value` for a float32 NaN). Modbus points never have a source timestamp
(`"source_timestamp": null` in the payload); `edge_timestamp` is the gateway receipt time.

Stopping the gateway can take up to one Modbus request timeout (`timeout_ms`) per device, in
parallel across devices, or one connect attempt; with host names, DNS resolution has no
guaranteed upper bound.

### Omron FINS/UDP device not delivering data

A FINS device (`fins.devices`, see `configs/gateway.fins.example.yaml` and
`docs/MVP4_FINS_DESIGN.md`) is a source of its own. FINS/UDP has no connection: `Connected` means
the PLC answered a read, `Disconnected` that a poll cycle ended without an answer, e.g.

```text
info    [runtime] event=source_started source_id=line1-cj2h protocol=fins_udp target=192.0.2.10:9600 items=6
warning [runtime] event=connection_state component=fins_udp source_id=line1-cj2h target=192.0.2.10:9600 state=Disconnected detail="timeout: no matching response within 500 ms (SID 0x02)" transitions=1
```

Only Memory Area Read (`01 01`) of DM words is ever sent. A timeout is retried once at once
(`retry.max_attempts`); after 3 consecutive cycles without any successful read the polling
interval backs off (1 s doubling up to 60 s, with jitter) until the PLC answers again. Typical
causes of `timeout`: wrong host/port, FINS node numbers (`plc.node`, `gateway.node`) that do not
match the PLC's FINS settings, a firewall, or an Ethernet unit that answers to a fixed UDP port
(set `local_port`, e.g. 9600). If the timeout detail says `discarded N datagram(s), last:
unexpected_sender`, answers arrive from another address or port than `host:port`;
`route_mismatch` means the node/network/unit fields of the answers do not match the configuration.
Points that could not be read are not published; they appear in `event=no_value_updates` with
`diagnostic` `timeout`, `send_failed`, `receive_failed`, `malformed_response`,
`fins_end_code_0xNNNN` or `decode_<reason>`. For a PLC-reported failure `last_status` is the raw
16-bit FINS end code (e.g. `0x00001103`): look it up in Omron W342 for the installed device; the
gateway deliberately does not interpret it, and every nonzero end code is a failed read. FINS
points never have a source timestamp.

Stopping the gateway can take up to one FINS request timeout (`timeout_ms`) per device.

The FINS host name is resolved whenever the source opens its UDP socket: at start, after a socket
error, and before every poll once three consecutive polls got no answer at all (timeouts or send
failures; an end code or a malformed response counts as an answer). A PLC whose name starts
pointing to another address (a replaced device, a recreated container) is therefore found again
after three unanswered polls plus the first backoff delay, with a `Connecting` transition per
attempt. With host names, each attempt includes a DNS lookup, which has no guaranteed upper
bound; numeric addresses avoid it.

## 14. Shutdown

Stop and remove the demo (containers and network):

```bash
docker compose down
```

Also remove the images used by the demo (the two locally built `ieg/*` images and the pulled
`eclipse-mosquitto` image):

```bash
docker compose down --rmi all
```

`docker compose down`, `docker compose stop` and `Ctrl+C` send SIGTERM. The gateway stops
producers, drains its queue for up to `runtime.shutdown_drain_timeout_ms`, disconnects and exits
with code 0 (observed: about one second). Its last log lines are:

```text
info [gateway] event=shutdown_requested signal=SIGTERM
info [runtime] event=stopping
info [opcua] event=stopped endpoint=opc.tcp://plant-simulator:4840
info [mqtt] event=stopped broker=tcp://mosquitto:1883
info [runtime] event=stopped delivered=... received=... queue_dropped=0 no_value=0 stopped_in_flight=0 shutdown_dropped=0
```

With persistence (section 18), points that were not delivered within the drain timeout are
written to the message store instead of being dropped, and `event=stopped` also reports
`stored=`, `replayed=`, `permanent_dropped=`, `memory_only_dropped=` and `backlog_messages=`.

Gateway exit codes: `0` requested shutdown, `1` start failure, `2` configuration error.

## 15. Compose Smoke Test

`scripts/compose-smoke-test.sh` verifies the demo end to end and runs in CI (`compose-demo` job).
It needs only Docker and Bash on the host:

```bash
scripts/compose-smoke-test.sh
```

It builds the images, starts the stack as a separate Compose project (`ieg-smoke`, random
loopback host ports, so it does not disturb a running demo), subscribes before the gateway
starts, and checks that:

- exactly the seven expected topics arrive;
- every payload parses as JSON (with the Python inside the simulator container) and contains
  the required fields with the expected asset, tag and unit;
- the gateway logs its start and both connections;
- after `docker compose restart mosquitto`, the same gateway process (unchanged container start)
  reconnects and publishes fresh telemetry (edge timestamps after the restart);
- after `docker compose restart plant-simulator`, the same gateway process reconnects, restores
  all seven monitored items and publishes fresh telemetry (source timestamps after the restart);
- the gateway container stops on SIGTERM with exit code 0 within the grace period.

The images are built once and the same stack is used for every phase; each wait is bounded, and
on failure the script prints the service states and recent logs.

It removes its containers and network when it finishes, also on failure.

## 16. Definition of Done

MVP 1 (v0.1.0) is complete: every criterion below is met.

| Criterion | Verified by |
|---|---|
| `docker compose up --build` starts all services | Compose smoke test (CI job `compose-demo`), section 4 |
| OPC UA subscriptions work | integration and end-to-end tests |
| normalized telemetry reaches MQTT | end-to-end tests, Compose smoke test |
| `mosquitto_sub` shows expected messages | section 5, Compose smoke test |
| OPC UA reconnect succeeds | Compose smoke test (simulator restart), adapter integration tests, section 10 |
| MQTT reconnect succeeds | Compose smoke test (broker restart), publisher integration tests, section 11 |
| unit tests pass | CI `build-test` jobs |
| integration test passes | CI `build-test` jobs |
| GitHub Actions build is green | CI badge in `README.md` |
| README and architecture documentation match actual behavior | `README.md`, `docs/ARCHITECTURE.md`, this runbook |

## 17. MVP 2 Mixed Demo (OPC UA + Modbus TCP)

`compose.mvp2.yaml` runs the MVP 1 services (reused unchanged from `compose.yaml`), a
deterministic Modbus TCP compressor simulator (`modbus-simulator/`) and the gateway with
`configs/gateway.mixed.example.yaml`. It uses the same host ports as the MVP 1 demo plus
`127.0.0.1:5020` for Modbus TCP, so run one demo at a time.

> Demo only, not a production security configuration: anonymous MQTT without TLS, OPC UA with
> security mode None, and Modbus TCP, which is plaintext and unauthenticated by design.

Start and observe:

```bash
docker compose down                                   # stop the MVP 1 demo if it runs
docker compose -f compose.mvp2.yaml up --build -d --wait
docker compose -f compose.mvp2.yaml ps
docker compose -f compose.mvp2.yaml exec mosquitto mosquitto_sub -t 'industrial/#' -v
docker compose -f compose.mvp2.yaml exec mosquitto \
    mosquitto_sub -t 'industrial/site01/line01/compressor01/#' -v
docker compose -f compose.mvp2.yaml logs -f edge-gateway modbus-simulator
```

| Service | Image | Host port | Purpose |
|---|---|---|---|
| `plant-simulator` | `ieg/plant-simulator:mvp1` | `127.0.0.1:4840` | OPC UA plant simulator |
| `modbus-simulator` | `ieg/modbus-simulator:mvp2` (built from `modbus-simulator/`) | `127.0.0.1:5020` | Modbus TCP compressor, unit ID 1 |
| `mosquitto` | `eclipse-mosquitto:2.0.22` | `127.0.0.1:1883` | MQTT broker |
| `edge-gateway` | `ieg/edge-gateway:mvp2` (same Dockerfile and sources as the MVP 1 demo) | none | gateway with the mixed configuration |

Expected topics: the seven OPC UA topics of section 5 and eleven Modbus topics under
`industrial/site01/line01/compressor01/`: `running`, `maintenance_mode`, `door_closed`,
`low_oil`, `outlet_pressure`, `suction_temperature`, `running_time`, `motor_current`,
`pressure_delta`, `oil_temperature` and `cycle_count`. The Modbus values are documented in
`modbus-simulator/README.md` (e.g. `suction_temperature` -12.5 from int16 -125 with scale 0.1,
`pressure_delta` -3500 from an int32 in low-word-first order, `oil_temperature` 48.25 from a
float32 in low-word-first order). The compressor runs for 50 s and stops for 10 s in a loop;
while stopped, `running` is `false` and `outlet_pressure` and `motor_current` are `0.0`.

Expected gateway lines after startup:

```text
info [runtime] event=started sources=2 mqtt_broker=mosquitto:1883 items=18 queue_capacity_points=10000 drain_timeout_ms=3000
info [runtime] event=source_started source_id=opcua-main protocol=opcua target=opc.tcp://plant-simulator:4840 items=7
info [runtime] event=source_started source_id=compressor-plc protocol=modbus_tcp target=modbus-simulator:5020 items=11
info [runtime] event=connection_state component=modbus_tcp source_id=compressor-plc target=modbus-simulator:5020 state=Connected detail="" transitions=1
info [runtime] event=connection_state component=mqtt target=mosquitto:1883 state=Connected detail="" transitions=1
info [runtime] event=connection_state component=opcua source_id=opcua-main target=opc.tcp://plant-simulator:4840 state=Connected detail="" transitions=1
```

Failure tests:

```bash
docker compose -f compose.mvp2.yaml restart modbus-simulator   # Modbus only
docker compose -f compose.mvp2.yaml restart mosquitto          # both protocols
```

After a Modbus simulator restart the gateway logs `component=modbus_tcp
source_id=compressor-plc ... state=Disconnected` and then `state=Connected`, and Modbus topics
resume within about a second of the simulator answering again; OPC UA topics keep publishing
throughout. After a Mosquitto restart both protocols resume (section 11).

Smoke test (also the CI job `compose-demo-mvp2`):

```bash
scripts/compose-mvp2-smoke-test.sh
```

It runs as Compose project `ieg-smoke-mvp2` with random loopback ports, checks the exact set of
18 topics (no collision between sources), protocols, values, scales and JSON types,
`"source_timestamp": null` for Modbus, a Modbus-only restart (Modbus recovers, the OPC UA oven
temperature has no gap above 5 s), a Mosquitto restart (both protocols recover) and a SIGTERM
shutdown with exit code 0. It prints the measured recovery times.

Stop: `docker compose -f compose.mvp2.yaml down`.

## 18. MVP 3 Store-and-Forward (SQLite persistence)

With `persistence.enabled: true` the gateway keeps telemetry in a local SQLite file while the
MQTT broker is unreachable, or when a publish fails in a retryable way, and publishes it later,
oldest first, with the original payload bytes (topics, values, source and edge timestamps). The
backlog survives gateway restarts. Delivery is at-least-once. Design and decisions:
`docs/MVP3_STORE_AND_FORWARD_DESIGN.md`; architecture summary: `docs/ARCHITECTURE.md` §2.8.

### 18.1 Enable

```yaml
persistence:
  enabled: true
  path: /var/lib/ieg/store.db   # the directory must exist and be writable by the gateway
  max_messages: 100000          # oldest dropped beyond this (overflow: drop_oldest)
  max_bytes: 67108864           # topic + payload bytes (64 MiB), not the file size
  overflow: drop_oldest         # or reject_new: keep the backlog, refuse new messages
  sync: full                    # or normal: fewer fsyncs (flash), may lose the last writes on power loss
```

Only `enabled` and `path` are needed; the other keys default to the values shown. The path is
used as written (no `~` expansion); a relative path is relative to the gateway's working
directory. The gateway does not create the directory. For a local run, for example:

```bash
mkdir -p data
# in a copy of the configuration: persistence: {enabled: true, path: data/store.db}
./build/gateway/gateway my-gateway.yaml
```

`configs/gateway.persistence.example.yaml` is the demo configuration with persistence; it uses
`/var/lib/ieg/store.db`, which exists in the gateway image (owned by the `gateway` user) but not
on a development host.

### 18.2 Demo

`compose.persistence.yaml` runs the MVP 1 demo with that configuration and keeps the store in
the named volume `gateway-store`:

```bash
docker compose down                                        # if another demo is running
docker compose -f compose.persistence.yaml up --build -d --wait
docker compose -f compose.persistence.yaml exec mosquitto mosquitto_sub -t 'industrial/#' -v
docker compose -f compose.persistence.yaml logs -f edge-gateway
docker compose -f compose.persistence.yaml down            # keeps the backlog volume
docker compose -f compose.persistence.yaml down -v         # also deletes the backlog
```

It uses the same host ports as the other demos; run one at a time. Its smoke test runs in CI
(`compose-demo-mvp3` job) and on its own Compose project, random ports and volume, so it does
not disturb a running demo:

```bash
scripts/compose-mvp3-smoke-test.sh
IEG_SMOKE_ARTIFACTS=/tmp/mvp3-smoke scripts/compose-mvp3-smoke-test.sh   # keep store snapshots
```

It stops Mosquitto, snapshots the stopped gateway's store (31 messages after about 6 s), recreates
the gateway with the broker still down and checks that the backlog is unchanged and growing,
restores Mosquitto, and checks that every stored message is published with the identical topic
and payload, in store-id order and before any newer telemetry (duplicates are reported, not
failed), that the store is empty afterwards and that it reopens cleanly. The end-to-end tests of
the gateway executable (`GatewayEndToEnd.StoreAndForward*`, `GatewayEndToEnd.StoredBacklog*`)
cover the same outside Docker.

### 18.2a Sizing and limits

Observations from `docs/MVP3_PERFORMANCE.md` (one laptop, virtual disk, broker on loopback):
starting points for sizing, not guarantees of the product. Repeat its benchmarks on the target
hardware and network.

- Disk for the store: observed about 1.4 × `max_bytes` + 8 MiB, or about 300 bytes ×
  `max_messages` + 8 MiB for messages like the demo's (246 bytes of topic + payload). The limits
  count only topic + payload bytes; SQLite's overhead comes on top. The file never shrinks; free
  pages are reused. The write-ahead log stayed at about 4 MiB while the gateway ran and is
  removed on a clean stop. Keep a margin.
- Keep free space on the store's filesystem: on a full disk the stored backlog is kept but cannot
  be replayed (deleting also needs space) until space is freed, and new telemetry is not stored
  meanwhile (MemoryOnly: one publish attempt per point, `memory_only_dropped`; with the broker
  also down, the memory queue drops the oldest points, `queue_dropped`).
- Storing costs little (1 000 messages/s: about 2 commits/s, under 4 % of one core with
  `sync: full`). The replay publishes one QoS 1 message at a time and waits for its PUBACK, so
  its rate is bounded by the broker round-trip time: about 3 000-6 000 messages/s were measured
  with the broker on the same host (a full default backlog of 100 000 messages in 20-35 s), and
  a broker 5 ms away bounds it at about 200 messages/s. Live data waits behind the backlog.
- `sync: normal` made short replays about 40 % faster on this slow-fsync disk (no difference in
  long, CPU-bound replays), at the cost of the most recent transactions on a power loss (§18.1).

### 18.3 Failure test — MQTT broker outage with persistence

```bash
docker compose -f compose.persistence.yaml stop mosquitto
sleep 30
docker compose -f compose.persistence.yaml start mosquitto
docker compose -f compose.persistence.yaml logs edge-gateway | grep -E 'store_|publish_'
```

Expected gateway lines (observed with the same executable against Mosquitto outside Docker;
abbreviated, with the demo's path and settings):

```text
info    [gateway] event=store_opened path=/var/lib/ieg/store.db backlog_messages=0 backlog_bytes=0 max_messages=100000 max_bytes=67108864 overflow=drop_oldest sync=full evicted_at_open=0
info    [runtime] event=started sources=1 ... persistence=enabled backlog_messages=0
warning [runtime] event=publish_failed status=Timeout retry=Retryable detail="publish failed before acknowledgement; delivery outcome unknown: ..." source=live action=retry attempts=1 note="further failures are summarized"
info    [runtime] event=store_forward_enter reason=publish_failed status=Timeout backlog_messages=0 backlog_bytes=0
info    [runtime] event=publish_recovered failed_points=1
info    [runtime] event=store_forward_exit replayed=72 duration_ms=16633
```

`reason=disconnected` instead of `reason=publish_failed` means that no publish was in flight when
the connection was lost. Between enter and exit, points are written to the store in batches
(about once per second); `event=telemetry_summary` (a debug line unless data was lost; set
`IEG_LOG_LEVEL=debug` to see it) reports `mode=store_forward`, `stored=` and `backlog_messages=`.
After the reconnect the subscriber receives the outage data first, oldest first, then live data.
The message that was in flight when the connection broke may arrive twice (its outcome was
unknown, so it was stored and sent again).

### 18.4 Restart with a backlog

```bash
docker compose -f compose.persistence.yaml stop mosquitto
sleep 20
docker compose -f compose.persistence.yaml stop edge-gateway      # stops with a backlog
docker compose -f compose.persistence.yaml start mosquitto
docker compose -f compose.persistence.yaml start edge-gateway
```

The first gateway process stores what it could not deliver and reports it (observed, abbreviated):

```text
info [runtime] event=stopped delivered=127 received=152 ... shutdown_dropped=0 stored=97 replayed=72 permanent_dropped=0 memory_only_dropped=0 backlog_messages=25
```

The next process publishes that backlog before any new data:

```text
info [gateway] event=store_opened path=/var/lib/ieg/store.db backlog_messages=25 backlog_bytes=6186 ...
info [runtime] event=store_forward_enter reason=backlog_at_startup status=none backlog_messages=25 backlog_bytes=6186
info [runtime] event=store_forward_exit replayed=25 duration_ms=210
```

### 18.5 Sizing, durability and delivery

- **Limits.** `max_messages` (default 100000) usually limits first: at N points per second the
  default bridges about 100000 / N seconds. `max_bytes` counts topic + payload bytes (the demo's
  messages are about 250 bytes each); the file on disk is larger (SQLite pages, write-ahead log)
  and does not shrink when the backlog is published. Keep `max_bytes` well below the free disk
  space: a full disk switches the gateway to memory-only (section 18.8).
- **Overflow.** `drop_oldest` keeps the most recent data (`store_evicted` counts the loss);
  `reject_new` keeps the oldest data and refuses new messages (`store_rejected`).
- **`sync`.** `full` flushes every store transaction to disk (survives power loss); `normal`
  survives a process crash but may lose the last transactions on power loss, with far fewer
  fsyncs (flash storage). Store writes are batched either way (at most about one per second
  during an outage).
- **Replay speed and latency.** The backlog is published one message per broker round trip
  (about 70 messages in 100 ms locally). While a backlog exists, new data is queued behind it, so
  its latency grows with the backlog.
- **At-least-once.** Duplicates are possible after a publish timeout (outcome unknown), after a
  crash before the delivered messages were acknowledged (at most 100 messages), and for a
  publish interrupted by shutdown. Consumers should tolerate them (e.g. de-duplicate by topic and
  `edge_timestamp`).
- **Shutdown.** Points that were not delivered are written to the store; writing them can make
  the shutdown take one store transaction longer than `runtime.shutdown_drain_timeout_ms`. The
  Compose `stop_grace_period` (15 s) covers this.

### 18.6 Inspect the backlog

The running gateway holds an exclusive lock on the file, so stop it first. With the `sqlite3`
command-line tool (not part of the gateway image):

```bash
sqlite3 data/store.db "SELECT count(*), coalesce(sum(length(CAST(topic AS BLOB)) + length(payload)), 0) FROM pending_messages;"
sqlite3 data/store.db "SELECT id, topic, attempts, datetime(created_at_ms / 1000, 'unixepoch') FROM pending_messages ORDER BY id LIMIT 10;"
```

For the demo, copy the file out of the volume while the gateway is stopped (`docker volume ls`
shows the volume name; Compose names it `<project>_gateway-store`):

```bash
docker compose -f compose.persistence.yaml stop edge-gateway
mkdir -p store-copy
docker run --rm -v industrial-edge-gateway-mvp3_gateway-store:/data -v "$PWD/store-copy":/out \
    ubuntu:24.04 cp -a /data/. /out/
docker compose -f compose.persistence.yaml start edge-gateway
sqlite3 store-copy/store.db "SELECT count(*) FROM pending_messages;"
```

Do not modify the table by hand while a gateway might use the file.

### 18.7 Unusable, locked and quarantined store files

- `event=store_quarantined path=... moved_to=<path>.quarantined-<timestamp> kind=Corrupt|Incompatible`
  (error level) at startup: the file was not a valid message store (damaged, another
  application's database, or written by a newer gateway version). The gateway moved it aside
  with its `-wal`/`-journal` files and continues with an empty store; live data keeps flowing.
  The quarantined backlog is **not** replayed automatically. After a downgrade, it can be
  replayed by moving the file back to `path` while a gateway version that understands it is
  stopped. Quarantined files are never deleted by the gateway; remove them when no longer needed.
- Exit code 2 with `cannot open the message store: '<path>' (Busy)`: another gateway instance
  uses the file. Stop it or give each instance its own `path`.
- Exit code 2 with `(CannotOpen)`: the directory does not exist or is not writable by the gateway
  (in a container: the mounted volume must be writable by uid 10002).

### 18.8 Logs and counters

| Log event | Meaning |
|---|---|
| `store_opened` | the store was opened; `backlog_messages` from a previous run |
| `store_forward_enter reason=disconnected\|publish_failed\|backlog_at_startup\|store_recovered` | new points go to the store from now on |
| `store_forward_exit replayed=N duration_ms=...` | the backlog was published; direct publishing again |
| `publish_failed ... source=live\|store action=retry\|dropped attempts=N` | first failed publish after a success; later ones are summarized |
| `message_dropped reason=max_attempts` | a stored message failed 10 attempts that reached the broker (e.g. the broker keeps rejecting it, or disconnects because it exceeds its maximum packet size) and was dropped |
| `replay_paused` / `replay_resumed` | 10 consecutive permanent rejections by the broker (e.g. `0x87 Not authorized` after an ACL change): nothing more is dropped; the head message is retried every 30 s. Check the broker's authorization for the gateway's topics |
| `store_full policy=drop_oldest` / `store_rejected` | the store reached its limits (first occurrence per outage) |
| `store_error op=... kind=Full\|Io\|Internal ...` | a store operation failed; memory-only (MVP 2 behavior) until a retry succeeds (`store_recovered`). Check disk space and the file system |
| `shutdown_not_stored points=N` | points that could not be stored at shutdown (store failing) |

`RuntimeStats` and the summary line report `stored`, `replayed`, `store_evicted`,
`store_rejected`, `store_errors`, `permanent_dropped`, `memory_only_dropped` (live points lost
after a failed publish while the store was unavailable), `backlog_messages`, `backlog_bytes` and
`mode=direct|store_forward|paused|memory_only`. The summary is a warning only when something was
lost or the store failed; publishes that failed and are retried from the store are not losses.
Failure counters (`publish_failed`, and in
`RuntimeStats` `timeout`, `rejected`, ...) count attempts, not messages; `delivered` includes the
replayed messages.

### 18.9 Configuration changes with a backlog

- Stored messages are published exactly as they were stored: a changed `mqtt.topic_prefix` (or a
  new payload format after an upgrade) does not apply to the existing backlog.
- Lower `max_messages`/`max_bytes` with `drop_oldest` trim the oldest stored messages at the next
  start (`evicted_at_open` in `event=store_opened`); with `reject_new` the backlog is kept and new
  messages are refused until it drains.
- `enabled: false` leaves the file untouched; its backlog is published when persistence is
  enabled again with the same `path`.

## 19. MVP 4 FINS/UDP Demo and Simulator

In progress, unreleased (docs/MVP4_FINS_DESIGN.md §14). The FINS/UDP PLC simulator
([fins-simulator/README.md](../fins-simulator/README.md)) is a Python standard-library process
that answers Memory Area Read (`01 01`) of DM words like a CJ2 CPU's Ethernet port, with a
deterministic register map and injectable faults. It is a test tool built from the project's
protocol notes, not evidence of interoperability with a real PLC.

### 19.1 Demo

```bash
docker compose -f compose.fins.yaml up --build -d --wait
docker compose -f compose.fins.yaml exec mosquitto mosquitto_sub -t 'industrial/#' -v
docker compose -f compose.fins.yaml logs -f edge-gateway fins-simulator
docker compose -f compose.fins.yaml down
```

Ten topics under `industrial/site01/line01/press03/` arrive every second
(`configs/gateway.fins.demo.yaml`; values in fins-simulator/README.md, "Register map"). Expected
gateway log lines:

```text
info [runtime] event=source_started source_id=press03-cj2 protocol=fins_udp target=fins-simulator:9600 items=10
info [runtime] event=connection_state component=fins_udp source_id=press03-cj2 target=fins-simulator:9600 state=Connected detail="" transitions=1
```

Read the simulator directly (host port 9600/udp, or `IEG_FINS_HOST_PORT`), with the bundled
read-only probe:

```bash
cd fins-simulator && python -m fins_simulator.client --port 9600 29001 8
```

### 19.2 Fault injection

Start the whole stack with a bundled scenario (`fins-simulator/scenarios/`):

```bash
IEG_FINS_SCENARIO=end-codes docker compose -f compose.fins.yaml up --build -d --wait
```

or change the running simulator's faults without restarting anything (SIGHUP reloads the
scenario file):

```bash
docker compose -f compose.fins.yaml cp fins-simulator/scenarios/misrouted.json \
    fins-simulator:/etc/fins-simulator/scenarios/none.json
docker compose -f compose.fins.yaml kill -s HUP fins-simulator
docker compose -f compose.fins.yaml logs fins-simulator | grep -E 'scenario_loaded|fault_injected'
```

Copy `none.json` the same way to remove the faults. A silent PLC: `docker compose -f
compose.fins.yaml pause fins-simulator` (`unpause` to resume). A recreated simulator usually gets
another IP address; the running gateway resolves the name again after three unanswered polls
(section 13, "Omron FINS/UDP device not delivering data").

| Scenario | Gateway log |
|---|---|
| `end-codes.json` | `event=no_value_updates ... tag=heartbeat ... last_status=0x00001103 diagnostic="fins_end_code_0x1103"` for the five points of D29010..D29013; the source stays `Connected` |
| `bad-values.json` | `no_value_updates ... tag=cycle_time ... diagnostic="decode_non_finite_value"` |
| `malformed.json` | `no_value_updates ... diagnostic="malformed_response"` now and then |
| `misrouted.json` | `state=Disconnected detail="timeout: ...; discarded 1 datagram(s), last: sid_mismatch"`, then `Connected` |
| `plc-offline.json` / `pause` | `state=Disconnected detail="timeout: ..."`, backoff, then `Connected` |
| `lossy-network.json` | mostly nothing: the immediate retry absorbs single losses; occasional `timeout` |
| `frozen.json` | nothing: the PLC answers, values stop changing (still `GOOD`) |

### 19.3 Process-level test (no Docker)

`scripts/fins/process-integration-test.sh` runs the gateway executable, the simulator and
Mosquitto as local processes on 127.0.0.1 and checks, in about 70 s: the published values
(including per-read consistency of word orders, signs, scales and bits), every fault family, a
silent PLC (SIGSTOP/SIGCONT), a PLC restart, a fixed response port with and without
`local_port`, a wrong PLC node, a PLC whose host name moves to another address (the gateway
resolves names through a test-only `LD_PRELOAD` library, `scripts/fins/hosts_override.c`, built
with `cc` by the test; no root needed), that
only Memory Area Read requests of the two planned blocks were sent with consecutive SIDs, and a
clean SIGTERM stop. It is also the CTest test
`fins_process_integration` (label `integration;fins`).

```bash
sudo apt-get install -y mosquitto mosquitto-clients     # broker and mosquitto_sub/pub
scripts/fins/process-integration-test.sh build/gateway/gateway
IEG_FINS_TEST_ARTIFACTS=/tmp/fins-test scripts/fins/process-integration-test.sh   # keep logs
```

Without mosquitto, mosquitto_sub/mosquitto_pub, a C compiler or Python ≥ 3.12 it skips (exit code 77;
`IEG_REQUIRE_INTEGRATION=1` makes it fail instead). `scripts/compose-fins-smoke-test.sh` checks the
Compose demo the same way (it needs Docker only).
