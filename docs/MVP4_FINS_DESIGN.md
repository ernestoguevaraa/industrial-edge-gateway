# MVP 4 — Omron FINS/UDP read-only acquisition (design and status)

**Status: steps 1–4 of 6 implemented — read-only `FinsUdpClient`, FINS codec, DM value decoders,
retry/backoff policy, the `OmronFinsSource` acquisition source, and its integration into the
gateway runtime and the YAML configuration (`fins:` section, protocol `fins_udp`).** The FINS
module still builds and is tested on its own (standalone CMake project); configurations without a
`fins` section behave exactly as before.
Nothing here has been tested against a real Omron PLC. Current state, open work and handoff
notes: [fins/HANDOFF.md](fins/HANDOFF.md).

Protocol notes and their evidence levels: [references/omron-fins](references/omron-fins/README.md).
Where a vendor manual (W342/W465) contradicts this document, the manual governs.

| Step | Content | State |
| --- | --- | --- |
| 1 | `FinsUdpClient`: UDP/9600, 10-byte header, node routing, Memory Area Read `01 01`, DM words `0x82`, SID and end-code validation; standalone build | **Done (this document)** |
| 2 | DM value decoders (bool bit, uint16/int16, uint32/int32/float32 with explicit word order, scaling) and failure classification / retry / backoff policy | **Done (§9, §10)** |
| 3 | `OmronFinsSource` (`IAcquisitionSource`): DM read planning (grouping), polling, error handling, status, backoff | **Done (§11)** |
| 4 | Runtime integration (`make_gateway_runtime()`, protocol `fins_udp`) and `fins:` YAML configuration | **Done (§12)** |
| 5 | Python standard-library FINS/UDP simulator and process-level integration tests | Planned |
| 6 | Final review for delivery | Planned |

## 1. Place in the architecture

The module follows the Modbus TCP layering (MVP 2) one to one; `OmronFinsSource` reuses the
`ModbusTcpSource` patterns (owner thread, injectable client factory and clock, backoff):

```text
Modbus (MVP 2)                               FINS (MVP 4)
-------------------------------------------  ---------------------------------------------------
modbus/decoder.hpp        pure decoding       fins/fins_frame.hpp    pure encode/classify   (step 1)
                                             fins/dm_decoder.hpp    pure value decoding    (step 2)
(retry logic inside the source)              fins/retry_policy.hpp  retry/backoff policy   (step 2)
modbus/modbus_client.hpp  IModbusClient        fins/fins_client.hpp   IFinsClient, FinsError (step 1)
modbus/libmodbus_client   libmodbus adapter    fins/fins_udp_client   POSIX UDP, no library  (step 1)
modbus/poll_plan (private) read planning       fins/dm_read_plan (private) read planning   (step 3)
modbus/modbus_tcp_source  IAcquisitionSource   fins/omron_fins_source IAcquisitionSource    (step 3)
```

- `gateway_fins_protocol` (`fins_frame.cpp`, `fins_client.cpp`): header encoding, the only
  command encoder (`encode_dm_read_request`, Memory Area Read of DM words — no write or arbitrary
  command can be built), request validation, response classification, the error vocabulary and
  the transport-neutral `IFinsClient` interface. No I/O.
- `gateway_fins_udp` (`fins_udp_client.cpp`): `FinsUdpClient`, one unconnected IPv4 UDP socket.
- `gateway_fins_source` (`omron_fins_source.cpp`, `dm_read_plan.cpp`): `OmronFinsSource`.
- Public headers expose no socket or third-party type (ADR-002); a fake `IFinsClient` replaces
  the real client in the source tests, as the fake device client does for Modbus.
- Dependencies: C++20 standard library and POSIX sockets only. `cmake/FinsDependencyGuard.cmake`
  (CTest `fins_dependency_guard`) fails if any FINS file includes anything else (for example
  open62541, libmodbus, Paho, SQLite, spdlog, yaml-cpp or nlohmann_json).

## 2. Wire format implemented

Request (18 bytes), fixture A of [TEST_VECTORS.md](references/omron-fins/TEST_VECTORS.md):

```text
ICF RSV GCT DNA DA1 DA2 SNA SA1 SA2 SID | MRC SRC AREA START  BIT COUNT
80  00  02  00  0A  00  00  14  00  01  | 01  01  82   71 49  00  00 02
```

- ICF `0x80` (command, response required), RSV `0x00`, GCT from the route (default `0x02`).
- Destination = configured PLC address, source = configured gateway address (`FinsRoute`).
- Start word and count are big-endian; bit position is always `00`.

Response: 10-byte header, command echo, two-byte end code, then `2 * count` data bytes; each DM
word is decoded big-endian with shifts (independent of CPU byte order). `as_int16()` gives the
two's-complement view of a raw word; wider types are step 2 and need a confirmed register map.

## 3. Response acceptance and correlation

`classify_dm_read_response()` applies these checks in order. **Foreign** datagrams are discarded
and the client keeps waiting until its deadline; **attributable** ones complete the request.

| # | Check | Failure → disposition / issue |
| --- | --- | --- |
| 0 | Sender is the configured host **and** UDP port (client, before classification) | discarded, `unexpected_sender` |
| 1 | At least 10 bytes | Foreign / `too_short_for_header` |
| 2 | ICF response bit `0x40` set | Foreign / `not_a_response` |
| 3 | Response DNA/DA1/DA2 = request's source; SNA/SA1/SA2 = request's destination | Foreign / `route_mismatch` |
| 4 | SID equals the outstanding request's SID | Foreign / `sid_mismatch` |
| 5 | At least 12 bytes (command echo readable) | Malformed / `truncated` |
| 6 | Command echo `01 01` | Foreign / `command_mismatch` |
| 7 | At least 14 bytes (end code readable) | Malformed / `truncated` |
| 8 | End code `00 00` | EndCodeError / `nonzero_end_code` (raw code kept) |
| 9 | Exactly `14 + 2 * count` bytes | Malformed / `length_mismatch` |

Mapping to the "minimum response acceptance rules" of
[FINS_UDP_PROTOCOL.md](references/omron-fins/FINS_UDP_PROTOCOL.md): rule 1 → checks 1/5/7;
rule 2 → check 0 (an unconnected socket with an explicit sender check, so foreign senders are
counted in diagnostics instead of being dropped silently by the kernel); rule 3 → checks 2–4/6;
rule 4 → check 8 runs before any decoding; rule 5 → check 9 (truncated *and* trailing data are
rejected); rule 6 → see below; rule 7 → distinct `FinsErrorKind`s.

SID handling (rule 6): exactly one outstanding request per client. Every **sent** request takes a
new SID (`first_sid`, default 1, incrementing, 255 wraps to 1; 0 is never used). A request that is
rejected before sending consumes no SID. Before each send, datagrams already queued on the socket
are drained (they can only be late or duplicate answers; bounded to 1024 per request). A late
answer that arrives *while* a newer request waits fails the SID check and is discarded. Residual
risk: an answer delayed across 255 later requests would match a reused SID; with the timeouts
used (≤ 60 s) and sequential polling this requires an extreme network delay.

Foreign datagrams never extend the deadline: the deadline is fixed when the request is sent.

Not checked, deliberately: RSV, and GCT (devices may decrement it). ICF bits other than `0x40`
are ignored (`0xC0` and `0xC1` are both accepted). **To verify against W465/W342** (§8).

## 4. Errors

`FinsErrorKind` (with its stable `to_string()`), following
[ERROR_CODES.md](references/omron-fins/ERROR_CODES.md):

| Kind | Diagnostic | When | I/O happened? |
| --- | --- | --- | --- |
| `InvalidRequest` | `invalid_request` | count 0, above the per-read limit, 16-bit overflow of `start + count - 1`, outside the configured DM area | no, nothing sent |
| `NotOpen` | `not_open` | read before `open()` or after `close()` | no |
| `SocketError` | `socket_error` | resolution (IPv4), `socket()`, local `bind()` | local only |
| `SendFailed` | `send_failed` | `sendto()` error or short send (`system_errno` kept) | attempted |
| `ReceiveFailed` | `receive_failed` | `poll()`/`recvfrom()` OS error | yes |
| `Timeout` | `timeout` | no attributable datagram before the deadline; detail counts discarded datagrams and the last reason | yes |
| `MalformedResponse` | `malformed_response` | attributable but truncated / wrong length | yes |
| `EndCode` | `fins_end_code_0xNNNN` | nonzero end code; `FinsError::end_code` keeps the raw 16-bit value, no textual meaning is invented | yes |

The client never retries; retry/backoff policy belongs to the acquisition source (§11), as in
`IModbusClient`. `FinsClientStats` counts sent requests, accepted responses, timeouts, malformed
responses, end-code errors, discarded and drained datagrams.

## 5. Configuration (`FinsUdpClientOptions`)

Validated at construction (`std::invalid_argument` listing every problem):

| Option | Default | Rule |
| --- | --- | --- |
| `host` | — | non-empty; resolved IPv4-only at `open()` (names allowed, e.g. a Compose service) |
| `port` | 9600 | 1..65535; responses accepted only from this port |
| `local_port` | 0 (ephemeral) | bind a fixed local port if the unit answers to a fixed port (§8) |
| `route.plc` / `route.gateway` | — | nodes 1..254 (0 and broadcast 255 rejected), networks 0..127, units any; PLC ≠ gateway node |
| `route.gateway_count` | 0x02 | 0..7 |
| `timeout` | 1000 ms | 1..60000 ms, per request (send → attributable response) |
| `limits.max_words_per_read` | 999 | 1..999 (hard cap `kMaxDmWordsPerRead`); lower values allowed |
| `limits.dm_area_words` | 32768 | 1..65536; reads must end within `D0..D(dm_area_words-1)`; lower values allowed |
| `first_sid` | 1 | 1..255 |

FINS node numbers are **not** derived from IP addresses (the field script's "last octet"
assumption is deliberately not built in).

## 6. Build

Standalone (no FetchContent, no third-party package, no network):

```bash
cmake -S standalone/fins -B build-fins        # warnings are errors by default here
cmake --build build-fins --parallel
ctest --test-dir build-fins --output-on-failure   # 7 tests, label "fins"

# Everything at once: direct g++ with exactly -std=c++20 -Wall -Wextra -Wpedantic -Werror,
# the CMake build + CTest, FetchContent/link checks; optionally sanitizers and no network at all.
scripts/fins/standalone-check.sh [--offline] [--sanitizers] [build-dir]
```

`standalone/fins/CMakeLists.txt` is a separate CMake project that includes only
`cmake/CompilerWarnings.cmake` (the project's full warning set: `-Wall -Wextra -Wpedantic
-Wconversion -Wsign-conversion -Wold-style-cast -Wuseless-cast …`) and `cmake/FinsTargets.cmake`.
`scripts/fins/offline-exec.sh` runs a command in an unprivileged network namespace with only
loopback (`unshare --map-root-user --net`), used by `--offline` to prove no download is needed.

Main build: `gateway/CMakeLists.txt` includes the same `cmake/FinsTargets.cmake`, so the FINS
libraries are built with the project warnings, and the seven harness-based FINS tests
(`fins_frame_tests`, `fins_udp_client_tests`, `fins_decoder_tests`, `fins_retry_policy_tests`,
`fins_read_plan_tests`, `fins_source_tests`, `fins_dependency_guard`) are ordinary CTest tests
of the full suite (label `fins`). Since step 4, `gateway_runtime` links `gateway_fins_source`
(PRIVATE) and `gateway_tests` links it for the GoogleTest-based FINS tests; the existing files
changed in step 4 are listed in [fins/HANDOFF.md](fins/HANDOFF.md).

The FINS tests use a tiny local harness (`gateway/tests/fins/fins_test_harness.hpp`) instead of
GoogleTest, because GoogleTest comes from github.com through FetchContent.

## 7. Tests

- `fins_frame_tests` (18 cases): header field order; fixture A request byte-exact; fixture B
  command body; non-default routing fields; request validation (zero count, configured and hard
  limits, DM area bound, 16-bit overflow); fixture A/B decoding (`[0x1234, 0xABCD]`, `0xFFFE` =
  65534 / −2); ICF/GCT variants; a 21-case negative table (every mutation of TEST_VECTORS.md plus
  each route byte, 9–17-byte truncations, trailing data, excess words) asserting disposition,
  issue and that the output buffer is untouched; raw end codes; precedence of foreign checks over
  the end code; undersized output buffer; stable diagnostic strings.
- `fins_udp_client_tests` (19 cases) against an in-process fake PLC on 127.0.0.1
  (`fake_fins_peer.hpp`, real UDP sockets, scripted per request): exact request on the wire and
  decoded words; SID sequence and wrap (`FE FF 01 02`); 999-word read; local port binding;
  timeout without fabricated data; foreign datagrams not extending the deadline; wrong SID, wrong
  sender (second socket), wrong route, wrong command echo and reflected request discarded; late
  response drained before the next request; late response discarded during the next request;
  duplicate response not completing a later request; nonzero end code; 13-byte, short and trailing
  responses; invalid requests never sent and consuming no SID; not-open/close/re-open; bind
  failure; option validation.
- `fins_decoder_tests` (12 cases, step 2): every type in both word orders, bits 0/1/14/15,
  two's complement edges, float32 NaN/±inf, scaling (also scale 1 → double, negative scale,
  overflow), option validation (word order, bit, scale), block bounds (before, after, straddling,
  empty), DM range against the limits, fixture A response decoded end to end, stable names.
- `fins_retry_policy_tests` (14 cases, step 2): classification of every error kind; no end code
  retried by default (including codes with "flag" bits such as `0x0040`, `0x8000`); operator
  rules (exact and masked); attempt bound; policy validation; worst-case duration; cross-cycle
  backoff (threshold, doubling, cap, no overflow, never faster than the poll interval); the
  retrying read with a scripted `IFinsClient` (`scripted_fins_client.hpp`: success, timeout then
  success, exhausted attempts, end code, non-retryable actions, stop during the pause) and over
  real UDP (first request lost, retry with SID 2 succeeds).
- `fins_read_plan_tests` (6 cases, step 3): contiguous merge in address order, overlapping points
  (bits of one word, 32-bit over a word), gap bridging only up to `max_gap_words`, word limit
  (a 32-bit point is never cut), end of the address space, poll grid.
- `fins_source_tests` (16 cases, step 3), with a manual clock and a thread-safe fake PLC
  (`fins_source_test_support.hpp`): configuration and `start()` validation (single start kept
  after an invalid request, second start rejected, stop before start, stop idempotent and final,
  no status on stop); grouped requests and every type decoded with the exact update fields;
  gap bridging and word limit; requested subset only; per-point decode failure; end code (block
  Bad with native status, not retried, cycle continues, stays Connected); timeout retried, then
  cycle ended with all remaining points Bad, Disconnected, recovery; single timeout recovered
  within the cycle; retry pause on the injected clock and poll grid kept; socket failure closes
  and reopens; open and factory failures; backoff sequence (1 s, 4 s, 8 s, 16 s, capped, back on
  the grid); partial failure is not a failed cycle; one case over real UDP with `FinsUdpClient`
  against the fake PLC peer.
- GoogleTest, in `gateway_tests` (step 4; these need yaml-cpp and the runtime, so they are part
  of the full build only):
  - `FinsConfig.*` (28 cases, `tests/config/fins_config_test.cpp`): documented defaults, default
    timeout capped by a short poll interval, every device and point option, routed addresses,
    the example file, existing examples without FINS, combination with OPC UA and Modbus, shared
    ephemeral local port; every rejection (missing/invalid node addresses, plc = gateway, ports,
    duplicate fixed `local_port`, timeout > poll, limits, retry settings, end-code syntax and
    duplicates, unknown keys, empty device list, reserved/invalid/duplicate source IDs across
    Modbus and FINS, duplicate (asset, tag), messages naming `fins`, `dm_address` syntax and
    range, types, `word_order`/`bit`/`scale` rules, DM area and per-read limit) and all errors
    reported at once.
  - `FinsSourceFactory.*`, `FinsItemTable.*`, `FinsMakeGatewayRuntime.*` (9 cases,
    `tests/runtime/fins_runtime_test.cpp`): locator, field-by-field mapping of device, points and
    retry settings, every loader-accepted device builds a source, invalid devices rejected at
    build time (`StartupError` through `make_gateway_runtime()`), item table order and bindings,
    FINS-only runtime and the example file without network activity.
  - `FinsEndToEnd.*` (2 cases): `GatewayRuntime` with a real `OmronFinsSource` and
    `FinsUdpClient` polling the fake PLC over UDP; checks the published points (asset, tag, unit,
    scaled and signed values, quality, `fins_udp`, no source timestamp) and that a block answered
    with end code `0x1103` publishes nothing and is counted with `last_status` `0x1103` and
    diagnostic `fins_end_code_0x1103`.
- `fins_dependency_guard`: include whitelist of every FINS file, plus the four permitted
  std-only project headers (`ieg/acquisition/acquisition_source.hpp`,
  `ieg/domain/telemetry.hpp`, `ieg/domain/data_quality.hpp`, `common/backoff.hpp`), which are
  scanned too.

**Test harness and GoogleTest.** The local harness exists only because GoogleTest cannot be
fetched in the restricted sandbox. The module is integrated (step 4), so the seven harness-based
tests can now move to GoogleTest (pending; keep the standalone build able to run them, or accept
that the standalone build then needs GoogleTest). The macros were kept one-to-one with GoogleTest
so the move is mechanical: `FINS_TEST(S, N)` → `TEST(S, N)`, `CHECK(c)` → `EXPECT_TRUE(c)`,
`CHECK_EQ`/`CHECK_SAME` → `EXPECT_EQ`, `REQUIRE(c)` → `ASSERT_TRUE(c)`, drop `FINS_TEST_MAIN()`
(link `GTest::gtest_main`) and the `fins_test_harness.hpp` include. The fakes
(`fake_fins_peer.hpp`, `scripted_fins_client.hpp`, `fins_source_test_support.hpp`) do not depend
on the harness.

Not covered yet: the Python simulator and process-level tests (step 5), behavior under real
packet loss/reordering on a network, and any real PLC.

## 8. Decisions and open points

Decided by the project owner (2026-12-01) after step 1; implemented as described:

1. **End codes.** Any nonzero end code is an unsuccessful read; the complete 16-bit code is kept
   (`FinsError::end_code`, diagnostic `fins_end_code_0xNNNN`). Bits that vendor documentation may
   describe as warning flags are **not** interpreted as a successful measurement. Step 2 adds only
   a retry classification on top (§10); it does not change this.
2. **Response port.** `local_port` stays configurable (0 = ephemeral, which worked in the earlier
   field test). W465 documents unit- and configuration-dependent response-port behavior; the
   behavior of each CJ2H/CJ2M in the plant is still unconfirmed.
3. **Limits.** CJ2 defaults: at most 999 words per Memory Area Read and 32,768 DM words
   (D00000–D32767). Lower limits are configurable; the requested range is validated before
   anything is sent (`validate_dm_read`, `validate_point_range`).

Still open (verify against W342/W465 and the installed equipment):

4. **Response header form.** ICF (`0xC0`/`0xC1`), GCT and address echo for routed (non-local)
   networks; only the direct local case (DNA = SNA = 0) is exercised by the fixtures.
5. **Node numbers.** 1..254 for both ends is a project rule; confirm the FINS/IP conversion mode
   (automatic/table) and node assignment of the gateway on the target network.
6. **Transient end codes.** Which end codes (if any) are worth an immediate retry on the installed
   devices; configure them in `RetryPolicy::retryable_end_codes` only after checking W342.
7. **Word order of 32-bit values** in the plant's PLC programs (Omron programs commonly store the
   low word at the lower address, but this must be confirmed per register map).

## 9. DM value decoders (step 2)

`ieg/fins/dm_decoder.hpp` turns raw DM words into `domain::TelemetryValue` with the same data
convention as the Modbus decoder (docs/MVP2_MODBUS_DESIGN.md, "Data convention"), so both
protocols publish identical value types and the YAML uses the same vocabulary (§12):

| Type | Words | Published value (no scale) | Options |
| --- | --- | --- | --- |
| `bool` | 1 | bit `bit` (0 = LSB .. 15) of D`address` | `bit` required; no `word_order`, no `scale` |
| `uint16` / `int16` | 1 | `std::uint64_t` / `std::int64_t` (two's complement) | optional `scale` |
| `uint32` / `int32` | 2 | `std::uint64_t` / `std::int64_t` | `word_order` required; optional `scale` |
| `float32` | 2 | `double` (IEEE 754 binary32; NaN/±inf rejected) | `word_order` required; optional `scale` |

- `word_order`: `high_word_first` → D`address` holds bits 31..16; `low_word_first` →
  D`address` holds bits 15..0. There is no default: the order must come from the PLC register map.
- `scale` (finite, nonzero): the value is published as `double(raw) * scale`; a non-finite
  result is an error.
- Errors (`DmDecodeError`, diagnostic `decode_<name>`): `insufficient_data`,
  `invalid_word_order`, `invalid_bit`, `invalid_scale`, `non_finite_value`. Option errors are
  reported before data errors; `validate_point()` checks options and `validate_point_range()`
  checks the DM range with the same limits as a read, both at configuration time.
- `DmBlock { start, words }` is what one read returns; `decode(point, block)` never reads outside
  it. Grouping points into read blocks (the FINS equivalent of the Modbus poll plan): §11.
- Deliberately not supported: BCD, strings, byte-swapped layouts, bit/word areas other than DM.

## 10. Retry and backoff policy (step 2)

`ieg/fins/retry_policy.hpp`. The client itself still never retries (step 1); the policy is
applied by `read_dm_words_with_retry()`, which `OmronFinsSource` uses for every block (§11).

| `FinsErrorKind` | `FailureClass` | Default action | Rationale |
| --- | --- | --- | --- |
| `InvalidRequest` | `request` | `abandon` | rejected locally; repeating cannot succeed (configuration error) |
| `NotOpen`, `SocketError`, `ReceiveFailed` | `socket` | `reopen` | local socket unusable; reopen (with backoff) first |
| `SendFailed` | `transport` | `next_cycle` | no route/buffer: an immediate resend rarely helps |
| `Timeout` | `no_response` | `retry_now` | the case an immediate retry fixes (lost datagram) |
| `MalformedResponse` | `protocol` | `next_cycle` | UDP checksums make corruption unlikely; a mismatch is usually systematic |
| `EndCode` | `plc_reported` | `next_cycle`, or `retry_now` if a configured rule matches | the module ships no vendor end-code table |

`RetryPolicy` (validated by `validate_policy()`):

| Field | Default | Rule |
| --- | --- | --- |
| `max_attempts` | 2 (one immediate retry) | 1..5 per read and cycle, first attempt included |
| `retry_delay` | 100 ms | 0..5000 ms before each immediate retry |
| `retryable_end_codes` | empty | `{mask, value}` rules, match when `(code & mask) == value`; nonzero mask, value within mask, must not match `0x0000` |
| `failed_cycles_before_backoff` | 3 | ≥ 1 |
| `backoff_initial` / `backoff_max` | 1 s / 60 s | 0 < initial ≤ max ≤ 1 h |

- Every retry is a new `read_dm_words()` call and therefore a new SID; a late answer to the
  previous attempt is discarded by the step 1 correlation rules.
- `read_dm_words_with_retry()` pauses through an injected, interruptible `RetryWait` (the source
  will pass its stop-aware clock); a stop during the pause ends the read with the last failure.
- `worst_case_read_duration(timeout, policy)` = `max_attempts × timeout + (max_attempts − 1) ×
  retry_delay` (2.1 s with the defaults and a 1 s timeout). `OmronFinsSource` requires only
  `timeout <= poll_interval` (the Modbus rule); a cycle that overruns skips poll slots instead of
  bursting (§11).
- Cross-cycle backoff: `next_poll_delay(poll_interval, n, policy)` returns the poll interval
  while `n < failed_cycles_before_backoff` consecutive cycles failed, then
  `max(poll_interval, min(backoff_initial × 2^(n − threshold), backoff_max))` (shared
  `common/backoff.hpp`, saturating). Jitter, as in the Modbus source, is left to the source.
- A failure is never published as a value: the source (§11) reports Bad updates without value
  with `diagnostic(error)` (e.g. `timeout`, `fins_end_code_0x0040`) and keeps the raw end code.

## 11. Acquisition source `OmronFinsSource` (step 3)

`ieg/fins/omron_fins_source.hpp`, an `acquisition::IAcquisitionSource` for one PLC. Lifecycle,
threading and callback contract are those of `ModbusTcpSource` (one worker thread owns the
client, created by an injectable factory; serialized callbacks; single `start()`; idempotent
`stop()` that ends waits at once and joins; stop from a callback only requests the stop).

**Configuration** (`FinsSourceConfig`, FINS-native; the runtime maps the YAML onto it, §12):
`source_id`, `client` (`FinsUdpClientOptions`: endpoint, route, timeout, DM limits),
`poll_interval`, `points` (`FinsPointConfig { locator, DmPoint }`). `Item::locator` refers to a
point's `locator`; the runtime uses `"<asset>/<tag>"` as Modbus does. `FinsSourceOptions`:
`retry` (§10), `backoff_jitter` (default 0.2), `jitter_seed`, `max_gap_words` (default 0).
The constructor validates everything and lists every problem: empty source ID, no points, empty
or duplicate locators, point options (`validate_point`), DM range against the client's limits
(`validate_point_range`), non-positive poll interval, `timeout > poll_interval`, client options,
retry policy, jitter outside [0, 1).

**Read planning** (`src/fins/dm_read_plan.*`): requested points sorted by address; a point joins
the current block if it overlaps it or starts at most `max_gap_words` words after its end, and the
block stays within `limits.max_words_per_read` (≤ 999). With the default `max_gap_words = 0` no
word is read that no point covers (as in Modbus, and as the reference notes recommend for
production); bridging small gaps trades a few unconfigured words for fewer round trips.

**Cycle**: every block once, strictly sequentially, each through `read_dm_words_with_retry()`
(the retry pause waits on the injectable clock and ends at once on stop). Cycles run on the fixed
grid `previous + poll_interval`; overrun slots are skipped (no burst).

| Block outcome (after immediate retries) | Points of the block | Rest of the cycle | Status |
| --- | --- | --- | --- |
| Success | Good with decoded value, or Bad `decode_<error>` per point | continues | Connected |
| End code | Bad, `native_status` = raw end code, `fins_end_code_0xNNNN` | continues | Connected (the PLC answered) |
| Malformed response | Bad, `malformed_response` | continues | Connected |
| Invalid request (cannot occur for validated points) | Bad, `invalid_request` | continues | unchanged |
| Timeout / send failure | Bad, `timeout` / `send_failed` | remaining blocks Bad with the same diagnostic; cycle ends | Disconnected |
| Socket failure | Bad, `receive_failed` / … | as above; client closed, reopened next cycle | Disconnected, then Connecting |

- Updates never carry a value for a failure and never repeat an old value; `source_timestamp`
  is always empty; `native_status` is set only for end codes.
- **Failed cycle** = a cycle in which no block was read successfully (also a cycle in which the
  client could not be created or opened). After `failed_cycles_before_backoff` consecutive failed
  cycles the next poll waits `next_poll_delay()` (jittered, never shorter than the poll interval);
  one successful block resets the count and the source returns to the poll grid. A cycle with one
  failing and one succeeding block is not failed, so one misconfigured block does not slow down
  the others.
- **Status** (transitions only): `Connecting` before (re)opening the client; `Connected` when the
  PLC first answers after that or after `Disconnected`; `Disconnected` with `"<diagnostic>:
  <detail>"` when a cycle ends because of the PLC/socket, or `"client_error: …"` / the open error.
  For UDP, `Connected` means "the PLC answered", not "a socket is open". A deliberate stop
  reports nothing.
- Not done, deliberately: splitting a block after an end code (Modbus splits on exception codes
  0x01–0x03). That would require interpreting end codes; with ranges validated before start, an
  end code is reported for the whole block. Revisit once transient/permanent end codes are known
  (§8 item 6).

## 12. Runtime integration and YAML configuration (step 4)

**YAML** (`fins.devices[]`, reference: `configs/gateway.fins.example.yaml`; model:
`config::FinsDeviceConfig` / `config::FinsPointConfig` in `gateway_config.hpp`). A configuration
may now consist of any combination of `opcua`+`assets`, `modbus` and `fins`, at least one.

| Key | Default | Rule |
| --- | --- | --- |
| `source_id` | required | `[a-z0-9][a-z0-9_-]{0,63}`, unique across Modbus and FINS devices, not `opcua-main` |
| `host` | required | non-empty, no whitespace; IPv4 address or host name |
| `port` | 9600 | 1..65535 |
| `local_port` | 0 (ephemeral) | 0..65535; a nonzero value is unique among the FINS devices (one socket per port) |
| `plc`, `gateway` | required | mappings `{network: 0..127 (0), node: 1..254 (required), unit: 0..255 (0)}`; `gateway` must be another (network, node) than `plc` |
| `poll_interval_ms`, `timeout_ms` | 1000, min(1000, poll) | exactly the Modbus rules (shared `parse_poll_timing`): 100..3600000, 10..60000, timeout ≤ poll |
| `max_words_per_read` | 999 | 1..999 |
| `dm_area_words` | 32768 | 1..65536 (D0..D(n-1)) |
| `max_gap_words` | 0 | 0..998 |
| `retry.max_attempts` | 2 | 1..5 |
| `retry.retry_delay_ms` | 100 | 0..5000 |
| `retry.retryable_end_codes` | `[]` | strings `0x` + four hex digits, nonzero, no duplicates; exact codes |
| `points[]` | at least one | `asset`, `tag` (unique across all sources, as for Modbus), `unit`, `dm_address` (decimal D number, 0..65535), `type` (`bool`, `uint16`, `int16`, `uint32`, `int32`, `float32`), `word_order` (required exactly for 32-bit types), `bit` (0..15, required exactly for `bool`), `scale` (finite, nonzero, not for `bool`) |

Every point must lie in `D0..D(dm_area_words-1)` and a 32-bit point needs `max_words_per_read ≥ 2`.
Errors name the file, line, column and path (`fins.devices[0].points[2].dm_address: ...`) and
are all reported at once, like every other section.

Deliberately **not** configurable in YAML (module defaults; available through the C++ API):
the FINS gateway count (GCT `0x02`), end-code masks (only exact codes), the cross-cycle backoff
(3 failed cycles, 1 s doubling to 60 s, jitter 0.2) and the first SID.

**Runtime** (`src/runtime/fins_source_factory.*`): `fins_source_config_from()` /
`fins_source_options_from()` map a device onto the configuration-independent FINS module (so the
module keeps building standalone), `make_fins_source()` creates an `OmronFinsSource` with
`FinsUdpClient`. `make_gateway_runtime()` creates one per device after the OPC UA and Modbus
sources; the item table lists FINS sources after Modbus ones, with protocol `fins_udp`, target
`<host>:<port>`, item IDs in point order and locator `<asset>/<tag>`. Published points carry
`"protocol": "fins_udp"` and `"source_timestamp": null`; failed reads are not published and are
counted per item in `event=no_value_updates` with `last_status` = raw end code (end-code
failures only) and the diagnostic. Connection states are logged as
`component=fins_udp` (see `docs/RUNBOOK.md`, "Omron FINS/UDP device not delivering data").
`OmronFinsSource` validates again when it is built; anything the loader would reject surfaces as
a `StartupError` (defence in depth).

**Not done in this step:** unifying `IFinsSourceClock` with `modbus::ISourceClock` (it would change
the Modbus source's public header for no functional gain; left as a refactoring option), a
Compose demo and a FINS simulator (step 5).

## 13. Validation record

Environment restrictions: [docs/fins/](fins/README.md) holds the unmodified output of
`scripts/alignerr-preflight.sh` before and after the dev environment was set up, and the output of
the latest `scripts/fins/standalone-check.sh --offline --sanitizers` run.

### Step 4 (integration: the complete project, as agreed)

| Check | Result |
| --- | --- |
| Full gateway, GCC 13 Debug, `-DGATEWAY_WARNINGS_AS_ERRORS=ON`, DEV_ENVIRONMENT.md substitute dependencies | builds; **CTest 591/591 pass** (545 pre-existing + 7 FINS standalone-harness tests + 39 new GoogleTest cases), 0 skipped/not run; integration tests with Mosquitto and the OPC UA simulator included (run twice, the second time on the final code) |
| Mutation check: 12 injected bugs in the loader (plc = gateway, duplicate `local_port`, DM range off by one, bool without bit, end code 0, FINS not counted as a source, default timeout not capped), the mapping (word order swapped, end codes dropped, bit dropped), the item table (wrong protocol) and the runtime factory (no FINS sources) | 12/12 detected (the timeout refactor also by the pre-existing Modbus test) |
| clang-format-18 over every C++ file of the repository | 0 findings |
| Whole-project CMake clang-tidy build (Clang 18, `-DGATEWAY_ENABLE_CLANG_TIDY=ON`, `-Werror`) | 0 findings (three findings in the new tests fixed: const, cognitive complexity, nested conditional) |
| `standalone-check.sh --offline --sanitizers` (FINS module alone, no network) | pass: 7/7 CTest, direct `-std=c++20 -Wall -Wextra -Wpedantic -Werror` build, ASan+UBSan, TSan, no FetchContent |
| Manual smoke test (not a committed test): the real `gateway` executable with `configs/gateway.fins.example.yaml` pointed at a throwaway Python FINS responder and the dev-environment Mosquitto | `source_started ... protocol=fins_udp`, `component=fins_udp ... state=Connected`, 24 points delivered (6 items × 4 cycles), `no_value=0`, clean shutdown on SIGINT |

### Step 3 (FINS components only, as agreed; the full gateway suite waits for step 4)

| Check | Result |
| --- | --- |
| `standalone-check.sh --offline --sanitizers` (network namespace with only `lo`) | pass: direct `g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror` 18 + 19 + 12 + 14 + 6 + 16 cases; CMake standalone 7/7 CTest; no FetchContent; only C/C++ runtime linked; ASan+UBSan 7/7; TSan 7/7 (no reports) |
| Clang 18 standalone build (project warnings, `-Werror`) + CTest | pass 7/7 |
| Main build, FINS targets only (GCC, `-DGATEWAY_WARNINGS_AS_ERRORS=ON`) + `ctest -L fins` | pass 7/7 |
| Mutation check: 12 injected bugs in the read planner and the source (gap and limit off by one, no sorting, missing native end code, end code aborting the cycle, remaining blocks not marked Bad, socket not closed, repeated statuses, no failed cycles, poll grid drift, timeout > poll accepted, retry pause ignored) | 12/12 detected |
| Repeated runs: `fins_source_tests` + `fins_udp_client_tests` 15×, `fins_source_tests` + `fins_retry_policy_tests` 10× with busy CPUs | 0 failures |
| clang-format-18, clang-tidy-18 (repo configuration, warnings as errors) on every FINS file | 0 findings (two test-helper findings fixed) |

### Step 2 (FINS components only, as agreed)

| Check | Result |
| --- | --- |
| `standalone-check.sh --offline --sanitizers` (network namespace with only `lo`) | pass: direct `g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror` 18 + 19 + 12 + 14 cases; CMake standalone 5/5 CTest; no FetchContent; only C/C++ runtime linked; ASan+UBSan 5/5; TSan 5/5 |
| Main build, FINS targets only (`--target`, GCC, `-DGATEWAY_WARNINGS_AS_ERRORS=ON`) + `ctest -L fins` | pass 5/5 |
| Mutation check: 16 injected bugs in the decoder and retry policy (word order, sign, bit index, NaN, scaled overflow, option checks, block bounds, timeout retry, attempt bound, default end-code retry, rule matching success, backoff floor/threshold, missing pause) | 16/16 detected |
| clang-format-18, clang-tidy-18 (repo configuration, warnings as errors) on every FINS file | 0 findings |
| Dependency guard negative check (`ieg/domain/telemetry_json.hpp`, which pulls in nlohmann_json) | rejected |

### Step 1

| Check | Result |
| --- | --- |
| Standalone CMake build + CTest in a network namespace with only `lo` | pass; no `_deps`, no `FETCHCONTENT` cache entries |
| Project warning set + `-Werror`, GCC 13.3 and Clang 18.1 (standalone) | pass |
| ASan + UBSan, TSan (standalone) | pass |
| Mutation check: 12 injected bugs in codec and client | 12/12 detected |
| Repeated runs of `fins_udp_client_tests` (40×, and 10× with all CPUs busy) | 0 failures |
| clang-format-18 over every C++ file of the repository; LF line endings | 0 findings |
| Whole-project CMake clang-tidy build (`-DGATEWAY_ENABLE_CLANG_TIDY=ON`, Clang 18, `-Werror`) | 0 findings |
| Full gateway, GCC Debug, `-Werror`, DEV_ENVIRONMENT.md substitute dependencies | CTest 548/548 (545 existing + 3 FINS at the time), 0 skipped |

The full-gateway results use the substitute dependency versions of
[DEV_ENVIRONMENT.md](DEV_ENVIRONMENT.md) (e.g. open62541 1.4.18 instead of 1.4.21, paho 1.3.13
instead of 1.3.16): strong evidence, **not** proof, that CI is green. The CMake developer warning
`CMP0048` printed at configure time comes from that substitute paho source and also appears
without any FINS change.

### To verify in the full development environment / CI

- [ ] CI matrix (GCC/Clang × Debug/Release) with the pinned FetchContent versions, `fins`
      label included (locally: GCC Debug full suite 591/591 with the substitute versions).
- [ ] CI clang-tidy and sanitizer jobs over the full suite with the pinned versions.
- [ ] Move the seven harness-based FINS tests to GoogleTest (§7); the module is integrated, so
      this is unblocked.
- [ ] Optional refactoring: one source clock interface for `ModbusTcpSource` and
      `OmronFinsSource` (`IFinsSourceClock` duplicates `modbus::ISourceClock`, §12).
- [ ] Step 5 (Python FINS simulator, Compose demo, process-level integration test): not implemented.
- [ ] §8 open items against the vendor manuals and a real CJ2H/CJ2M on an authorized network.
