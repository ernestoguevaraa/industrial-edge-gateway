# SLMP PLC Simulator

Deterministic Mitsubishi SLMP server (Python standard library, asyncio) that simulates the D
registers of one bottle filler, `Site01/Line02/Filler01`. It speaks **SLMP 3E binary frames over
TCP**, the subset the gateway uses (MVP 5, `docs/MVP5_SLMP_DESIGN.md`). It is the PLC of the SLMP
end-to-end tests (`gateway/tests/integration/slmp_end_to_end_test.cpp`) and is never part of the
gateway image.

> Demo and test only. SLMP is plaintext and unauthenticated; the simulator accepts any client. Do
> not expose it outside an isolated development network. A simulator that agrees with the
> gateway does not establish compatibility with a real PLC: its protocol code was written
> independently of the gateway's C++ codec (from the same frame layout), and both follow the
> documented fixtures, but no real MELSEC device has been tested.

## Run

Docker (the image's `HEALTHCHECK` performs a real Device Read of D0):

```bash
docker build -t slmp-simulator slmp-simulator
docker run --rm -p 5000:5000 slmp-simulator
```

With the gateway and Mosquitto: `docker compose -f compose.slmp.yaml up --build -d --wait` (see
RUNBOOK section 19). CI runs the tests below (job `slmp-simulator`), the gateway's SLMP end-to-end
tests against this simulator, `scripts/slmp/integration-test.sh` (job `slmp-integration`) and the
Compose smoke test (job `compose-demo-slmp`).

Local (Python ≥ 3.12, no dependencies at runtime):

```bash
cd slmp-simulator
python -m venv .venv && . .venv/bin/activate
pip install -e '.[dev]'
python -m slmp_simulator --log-format text
python -m pytest
```

SIGINT/SIGTERM stop it cleanly (connections closed, exit code 0). Invalid settings exit with code
2, a port that cannot be opened with code 1.

## Settings

Each setting is an environment variable with a matching command-line flag; flags override the
environment. Integers may be decimal or `0x` hexadecimal.

| Variable                     | Flag                  | Default   | Meaning |
|------------------------------|-----------------------|-----------|---------|
| `SLMP_SIM_HOST`              | `--host`              | `0.0.0.0` | Bind address |
| `SLMP_SIM_PORT`              | `--port`              | `5000`    | TCP port (SLMP has no standard port; this is the simulator's) |
| `SLMP_SIM_TICK_MS`           | `--tick-ms`           | `1000`    | Model step, 100..60000 |
| `SLMP_SIM_D_POINTS`          | `--d-points`          | `8000`    | D registers D0..D(n-1); reads beyond answer `0xC056` |
| `SLMP_SIM_NETWORK`           | `--network`           | `0x00`    | Served request destination: network |
| `SLMP_SIM_STATION`           | `--station`           | `0xFF`    | ... station (own station) |
| `SLMP_SIM_MODULE_IO`         | `--module-io`         | `0x03FF`  | ... module I/O (own CPU) |
| `SLMP_SIM_MULTIDROP`         | `--multidrop`         | `0x00`    | ... multidrop station |
| `SLMP_SIM_IDLE_TIMEOUT_MS`   | `--idle-timeout-ms`   | `0` (off) | Close a connection that sent no request for this long (like a PLC's alive check) |
| `SLMP_SIM_RESPONSE_DELAY_MS` | `--response-delay-ms` | `0`       | Delay before every response (provokes client timeouts) |
| `SLMP_SIM_LOG_LEVEL`         | `--log-level`         | `INFO`    | `DEBUG`, `INFO`, `WARNING`, `ERROR` |
| `SLMP_SIM_LOG_FORMAT`        | `--log-format`        | `json`    | `json` (one object per line) or `text` |

## Protocol

Request: subheader `50 00`, network, station, module I/O (LE), multidrop, request data length
(LE), monitoring timer, command, subcommand, request data. Response: `D0 00`, the request's routing
echoed, data length, end code, then the D words (little-endian) or, for a nonzero end code, 9
bytes of error information (routing, command, subcommand of the failed request). Any number of
connections; requests on one connection are answered in order. Bytes that are not a 3E binary
request (another subheader, ASCII code, an impossible data length) close the connection.

Only **Device Read `0401`, subcommand `0000`, device D (`0xA8`)** is served. End codes (the
simulator's choice, modelled on the MELSEC/SLMP code families; **not** a reference for a real
PLC's codes, which the PLC/module manual defines):

| End code | When |
|---|---|
| `0xC051` | number of points 0 or above 960 |
| `0xC056` | the read goes beyond D(d_points-1) |
| `0xC059` | any other command or subcommand (e.g. writes `1401`, bit units `0001`) |
| `0xC05C` | any other device code |
| `0xC061` | request data length does not fit Device Read |
| `0x4A01` | request destination other than the served route |

The monitoring timer is accepted and ignored (there is no other station to wait for).

## Register map (decimal D numbers)

Values are a pure function of the tick counter `n` (ticks since start). The filler runs for 50
ticks, then stops for 10, and the cycle repeats; the alarm is set in the last 5 stop ticks.
Registers that are not listed read as 0. `configs/gateway.slmp.example.yaml` maps exactly these
points.

| D | Tag | Type | Raw value | Published value (gateway) |
|---|---|---|---|---|
| 100 | `state` | uint16 | running: `2`, stopped: `1` | `2` / `1` |
| 101 | `temperature` | int16, scale 0.1 | `-125` (`0xFF83`) | `-12.5` degC |
| 102-103 | `bottle_count` | uint32, low word first | `100000 + 2 * running ticks` | integer ≥ 100000, +2 per running tick |
| 104-105 | `fill_volume` | float32, low word first | running: `500.25`, stopped: `0.0` | `500.25` / `0.0` ml |
| 200 bit 0 | `running` | bool | `n mod 60 < 50` | `true` / `false` |
| 200 bit 15 | `alarm` | bool | `n mod 60 >= 55` | `true` / `false` |
| 300-301 | `line_speed_delta` | int32, high word first | `-3500` (`0xFFFF 0xF254`) | `-3500` 1/min |
| 302-303 | `nozzle_pressure` | float32, high word first | `2.5` (`0x4020 0x0000`) | `2.5` bar |
| 400 | `heartbeat` | uint16 | `n mod 65536` | integer, +1 per tick |
