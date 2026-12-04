# Omron FINS/UDP PLC Simulator

Deterministic FINS/UDP server (Python standard library, asyncio) that behaves like the built-in
Ethernet port of an Omron CJ2 CPU for the **read-only** subset the gateway uses: Memory Area
Read (`01 01`) of DM words (area `0x82`). It simulates one hydraulic press,
`site01.line01.press03`, and can inject deterministic faults (lost, late, duplicated, misrouted
or malformed responses, FINS end codes, bad values, frozen values). It is the FINS data source of
the MVP 4 demo (`compose.fins.yaml`) and of the process-level integration test
(`scripts/fins/process-integration-test.sh`), and it is never part of the gateway image.

> Demo and test tool only. FINS/UDP is plaintext and unauthenticated; the simulator answers any
> client. Do not expose it outside an isolated development network. It is **not** evidence of
> interoperability with a real PLC: protocol details follow the project's notes in
> [docs/references/omron-fins](../docs/references/omron-fins/README.md), not a device capture.

## Run

Docker:

```bash
docker build -t fins-simulator fins-simulator
docker run --rm -p 9600:9600/udp fins-simulator
docker run --rm -p 9600:9600/udp -e FINS_SIM_SCENARIO=/etc/fins-simulator/scenarios/end-codes.json fins-simulator
```

Local (Python ≥ 3.12):

```bash
cd fins-simulator
python -m venv .venv && . .venv/bin/activate
pip install -e '.[dev]'
python -m fins_simulator --log-format text
python -m pytest
```

Read a few words with the bundled read-only probe (it can only send Memory Area Read):

```bash
python -m fins_simulator.client --port 9600 --plc-node 10 --gateway-node 20 29001 8
# {"end_code": "0x0000", "words": [1, 1500, 65530, 0, 0, 16416, 65534, 11072]}   (at tick 0)
```

The probe exits 0 for end code `0x0000`, 3 for a nonzero end code and 1 without a matching
response.

Signals: SIGINT/SIGTERM stop the simulator cleanly (delayed responses cancelled, sockets closed,
exit code 0). SIGHUP reloads the scenario file (see below).

## Settings

Each setting is an environment variable with a matching command-line flag; flags override the
environment. An invalid setting or scenario file exits with code 2; a port that cannot be bound
exits with code 1.

| Variable                       | Flag                   | Default   | Meaning |
|--------------------------------|------------------------|-----------|---------|
| `FINS_SIM_HOST`                | `--host`               | `0.0.0.0` | Bind address (IPv4) |
| `FINS_SIM_PORT`                | `--port`               | `9600`    | FINS/UDP port (0 = ephemeral, for tests) |
| `FINS_SIM_NETWORK`             | `--network`            | `0`       | PLC FINS network (0..127) |
| `FINS_SIM_NODE`                | `--node`               | `10`      | PLC FINS node (1..254) |
| `FINS_SIM_UNIT`                | `--unit`               | `0`       | PLC FINS unit (0 = CPU unit) |
| `FINS_SIM_DM_AREA_WORDS`       | `--dm-area-words`      | `32768`   | DM words D0..D(n-1) that exist (1..65536) |
| `FINS_SIM_MAX_WORDS_PER_READ`  | `--max-words-per-read` | `999`     | Largest read answered (1..999) |
| `FINS_SIM_RESPONSE_PORT`       | `--response-port`      | `0`       | 0: answer to the request's source port; otherwise always answer to this UDP port |
| `FINS_SIM_TICK_MS`             | `--tick-ms`            | `1000`    | Model step (100..60000) |
| `FINS_SIM_SCENARIO`            | `--scenario`           | (none)    | Fault scenario JSON file |
| `FINS_SIM_SUMMARY_S`           | `--summary-s`          | `60`      | Period of the `counters` log line (0 = off) |
| `FINS_SIM_HEALTHCHECK_NODE`    | `--healthcheck-node`   | `0`       | FINS source node of the health check, never faulted (0 = automatic: 254, or 253 if the PLC is node 254; must differ from the PLC node) |
| `FINS_SIM_LOG_LEVEL`           | `--log-level`          | `INFO`    | `DEBUG`, `INFO`, `WARNING`, `ERROR` |
| `FINS_SIM_LOG_FORMAT`          | `--log-format`         | `json`    | `json` (one object per line) or `text` |

The defaults match `configs/gateway.fins.example.yaml` (PLC node 10; the gateway uses node 20).
`FINS_SIM_RESPONSE_PORT` mimics an Ethernet unit that answers to a fixed UDP port instead of the
request's port: a gateway with an ephemeral `local_port` then times out, and one with
`local_port` set to that port works (see `docs/RUNBOOK.md`).

## Protocol behavior

Requests are handled one datagram at a time, independently of the sender (UDP has no
connection). The response always comes from the FINS port (so the gateway's sender check passes)
and goes to the requesting host.

| Datagram | Reaction |
|---|---|
| Memory Area Read `01 01`, area `0x82`, bit `00`, `1 ≤ count ≤ max_words_per_read`, inside the DM area | End code `0x0000` and `count` words, big-endian |
| Header: ICF `0xC0`, RSV `00`, GCT `02`; destination = request source; source = request destination; same SID | (every response) |
| A DM word the register map does not define (inside the DM area) | Reads as `0`, like unused PLC memory |
| `count` = 0 | End code `0x0000` without data (the gateway never sends it) |
| `count` > `max_words_per_read` | End code `0x110B` |
| First word outside the DM area / last word outside it | End code `0x1103` / `0x1104` |
| Memory area other than `0x82` | End code `0x1101` |
| Bit position not `00` | End code `0x110C` |
| Parameters shorter / longer than 6 bytes | End code `0x1002` / `0x1001` |
| Any other command, **including Memory Area Write `01 02`** | End code `0x0401`; memory is never changed; logged once per client and command as `event=command_rejected` |
| ICF bit `0x01` (no response requested) | Processed, not answered |
| Shorter than 12 bytes, a response (ICF bit `0x40`), or addressed to another network/node/unit | Not answered; logged once per client and reason as `event=request_ignored` (e.g. `reason=destination_mismatch`) |

Destination network `0` (the local network) is accepted for any configured PLC network. The
nonzero end codes are this simulator's conventions, chosen after the end-code groups of Omron
W342 (section 5-1-3); they are not a statement about a particular CPU. The gateway does not
interpret end codes anyway: it reports any nonzero code as `fins_end_code_0xNNNN`.

## Register map (DM words, decimal addresses)

The values are a pure function of the tick counter `n` (ticks since start, 1 s by default). The
press runs for 50 ticks, is in alarm for 5 ticks, idles for 5 ticks, and the 60-tick cycle
repeats. D29001..D29006 and D29010 use the addresses and types of
`configs/gateway.fins.example.yaml`; `configs/gateway.fins.demo.yaml` maps every point below.

| DM word | Tag | Type (gateway) | Raw value | Published value (gateway) |
|---|---|---|---|---|
| D29001 | `state` | uint16 | `1` running, `2` alarm, `0` idle | `0`/`1`/`2` |
| D29002 | `pressure` | int16, scale 0.1 | running: `1500 + 5 * (n mod 10)`; stopped: `-8` (`0xFFF8`) | 150.0..154.5 bar in 0.5 steps; −0.8 stopped |
| D29003-D29004 | `production_count` | uint32, `low_word_first` | `65530 + strokes` (one stroke per running tick) | integer ≥ 65530, +1 per running tick; crosses 65535 after six strokes |
| D29005-D29006 | `cycle_time` | float32, `low_word_first` | running: `2.5 + 0.25 * (n mod 4)`; stopped: `0.0` | 2.5/2.75/3.0/3.25 s; 0.0 stopped |
| D29007-D29008 | `ram_position` | int32, `high_word_first` | running: `-120000 + 2500 * (n mod 8)`; stopped: `-120000` (`0xFFFE 0x2B40`) | −120000..−102500 µm |
| D29009 | — | — | `0` (not mapped) | — |
| D29010 bit 0 | `running` | bool | `1` while running | `true`/`false` |
| D29010 bit 1 | `door_closed` | bool | always `1` | `true` |
| D29010 bit 15 | `alarm` | bool | `1` during the 5 alarm ticks | `true`/`false` |
| D29011 | `heartbeat` | uint16 | `n mod 65536` | integer, +1 per tick (wraps) |
| D29012-D29013 | `motor_power` | float32, `high_word_first` | running: `7.75` (`0x40F8 0x0000`); stopped: `0.0` | 7.75 / 0.0 kW |

At tick 0: `D29001..D29013 = 1, 1500, 0xFFFA, 0x0000, 0x0000, 0x4020, 0xFFFE, 0x2B40, 0, 0x0003,
0, 0x40F8, 0x0000`.

## Fault scenarios

A scenario is a JSON file given with `--scenario` / `FINS_SIM_SCENARIO`. It is validated
strictly at startup (unknown keys, wrong types and out-of-range values exit with code 2) and can
be reloaded without a restart with SIGHUP (`kill -HUP <pid>`, `docker compose kill -s HUP
fins-simulator`); an invalid file is then reported as `event=scenario_reload_failed` and the
active scenario stays. A reload restarts the rule counters and time windows. Examples:
[`scenarios/`](scenarios/) (also in the image under `/etc/fins-simulator/scenarios/`).

```json
{
  "description": "free text, logged when the scenario is loaded",
  "freeze": false,
  "memory": {"29005": ["0x0000", "0x7FC0"]},
  "faults": [
    {"name": "status-block", "type": "end_code", "end_code": "0x1103", "dm_start": 29010, "dm_end": 29013},
    {"name": "lost", "type": "drop", "every": 3, "skip": 10, "count": 5}
  ]
}
```

- `memory`: DM words that replace the model's values (and the zeros of unmapped words). Keys are
  decimal DM numbers (`"29005"` or `"D29005"`), values a word or a list of consecutive words
  (integers or `"0x...."` strings).
- `freeze`: `true` stops the process model; the PLC keeps answering with the same values (the
  gateway still publishes them as `GOOD`: a valid FINS response says nothing about freshness).
- `faults`: ordered rules. For every request the simulator answers, the **first rule that
  applies** changes the response; without one, the normal response is sent. Requests the
  simulator does not answer at all, and requests of the health check node (see "Health check"),
  never reach the rules.

Selector keys (all optional):

| Key | Meaning |
|---|---|
| `dm_start`, `dm_end` | Only DM reads that touch at least one word of `D<dm_start>..D<dm_end>` (inclusive; `dm_end` defaults to `dm_start`) |
| `source_node` | Only requests from this FINS source node (SA1) |
| `after_s`, `until_s` | Only between these times, in seconds since the scenario was (re)loaded |
| `skip` | Let the first `skip` requests the rule sees through |
| `every` | Then apply to every `every`-th request it sees (default 1 = all) |
| `count` | Apply at most `count` times |

A request a rule sees but does not apply to (skipped, not the `every`-th, `count` exhausted)
falls through to the next rule.

Mind the gateway's request pattern: the demo configuration sends two reads per poll (D29001+8,
then D29010+4), so an even `every` without a `dm_start` filter always hits the same block. Use an
odd `every` to spread a fault over both blocks, or `dm_start`/`dm_end` to target one.

Fault types, and what the gateway is expected to report (docs/MVP4_FINS_DESIGN.md §3, §4, §11):

| `type` | Parameters | Effect | Gateway |
|---|---|---|---|
| `drop` | — | No response | `timeout`; retried once at once, so a single loss is invisible |
| `delay` | `delay_ms` (required) | Response sent late | Later than `timeout_ms`: `timeout`, the late answer is drained or discarded (`sid_mismatch`) |
| `duplicate` | `copies` (2..10, default 2), `interval_ms` | Response sent several times | First copy accepted; the others are drained before the next request |
| `end_code` | `end_code` (required, nonzero) | Command echo + end code, no data | `fins_end_code_0xNNNN`, `last_status` = raw code, not retried; stays `Connected` |
| `wrong_sid` | — | SID + 1 | Discarded (`sid_mismatch`) → `timeout` |
| `wrong_route` | — | Response destination node changed | Discarded (`route_mismatch`) → `timeout` |
| `wrong_command` | `command` (default `0x0501`) | Other command echo | Discarded (`command_mismatch`) → `timeout` |
| `not_response` | — | ICF response bit cleared | Discarded (`not_a_response`) → `timeout` |
| `wrong_sender` | — | Sent from another UDP port | Discarded (`unexpected_sender`) → `timeout` |
| `truncate` | `length` (bytes kept; default: all but the last two) | Short response | `malformed_response` (below 10 bytes: discarded → `timeout`) |
| `trailing` | `extra_bytes` (1..1024, default 2) | Zero bytes appended | `malformed_response` |

Every type except `drop` also accepts `delay_ms` (e.g. a late duplicate). Numbers such as
`end_code` and `command` may be written as `"0x1103"`.

Example scenarios:

| File | Effect on the demo gateway (`configs/gateway.fins.demo.yaml`) |
|---|---|
| `none.json` | No faults |
| `lossy-network.json` | Drops, duplicates and late answers; the retry bridges most losses, some reads fail with `timeout` |
| `plc-offline.json` | Silent from 20 s to 50 s: `Disconnected`, backoff, then `Connected` again |
| `end-codes.json` | `running`, `door_closed`, `alarm`, `heartbeat`, `motor_power` fail with `fins_end_code_0x1103`; the first block is unaffected |
| `malformed.json` | Intermittent `malformed_response` |
| `misrouted.json` | Ten unattributable answers in a row → `timeout`s, then normal operation |
| `bad-values.json` | `cycle_time` fails with `decode_non_finite_value`; other points unaffected |
| `frozen.json` | Values stop changing; still published as `GOOD` |

## Logs

One JSON object per line (or text with `--log-format text`), with `event` = `started`,
`scenario_loaded`, `request_ignored`, `command_rejected`, `fault_injected` (first application of
each rule; later ones at DEBUG), `counters` (every `FINS_SIM_SUMMARY_S`), `stopped`,
`scenario_reload_failed`, and `request` (DEBUG, one per answered request with the requester's
FINS address `source`, SID, command, range, end code and fault). `counters` and `stopped` carry
`received`, `ignored`, `health` (health check requests), `answered`, `normal`, `end_code`,
`faulted`, `sent`, `tick` and the applications per rule.

## Health check

`python -m fins_simulator.healthcheck` (the image's `HEALTHCHECK`) reads D0 with a real FINS
request from the health check node (`FINS_SIM_HEALTHCHECK_NODE`; automatic: 254, or 253 if the
PLC is node 254) and succeeds on end code `0x0000`. Requests from that node are answered
normally and never reach the fault rules: the check reports whether the simulator serves,
whatever the active scenario, and Docker's probes (every second while a container starts) neither
fail because of a scenario nor consume its rule counters, which stay those of the gateway. A
frozen (paused) or stopped simulator fails the check. Do not give the gateway the health check
node, or its requests are never faulted either. With `FINS_SIM_RESPONSE_PORT` equal to
`FINS_SIM_PORT` the check cannot receive its answer inside the container; disable it there.
