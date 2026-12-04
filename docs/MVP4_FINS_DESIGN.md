# MVP 4 — Omron FINS/UDP read-only acquisition (design and status)

**Status: steps 1–5 of 6 implemented — read-only `FinsUdpClient`, FINS codec, DM value decoders,
retry/backoff policy, the `OmronFinsSource` acquisition source, its integration into the
gateway runtime and the YAML configuration (`fins:` section, protocol `fins_udp`), and its
validation against a separate FINS/UDP PLC simulator process through the complete telemetry
pipeline (§14).** The FINS module still builds and is tested on its own (standalone CMake
project); configurations without a `fins` section behave exactly as before.
Nothing here has been tested against a real Omron PLC. Current state, open work and handoff:
§13 and §14.

Protocol notes and their evidence levels: [references/omron-fins](references/omron-fins/README.md).
Where a vendor manual (W342/W465) contradicts this document, the manual governs.

| Step | Content | State |
| --- | --- | --- |
| 1 | `FinsUdpClient`: UDP/9600, 10-byte header, node routing, Memory Area Read `01 01`, DM words `0x82`, SID and end-code validation; standalone build | **Done (this document)** |
| 2 | DM value decoders (bool bit, uint16/int16, uint32/int32/float32 with explicit word order, scaling) and failure classification / retry / backoff policy | **Done (§9, §10)** |
| 3 | `OmronFinsSource` (`IAcquisitionSource`): DM read planning (grouping), polling, error handling, status, backoff | **Done (§11)** |
| 4 | Runtime integration (`make_gateway_runtime()`, protocol `fins_udp`) and `fins:` YAML configuration | **Done (§12)** |
| 5 | Python standard-library FINS/UDP simulator, Compose demo and process-level integration tests | **Done (§14)** |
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
(PRIVATE) and `gateway_tests` links it for the GoogleTest-based FINS tests; the integration uses the existing runtime and test targets.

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
- `fins_source_tests` (21 cases, step 3; 5 added by the step 5 fix), with a manual clock and a thread-safe fake PLC
  (`fins_source_test_support.hpp`): configuration and `start()` validation (single start kept
  after an invalid request, second start rejected, stop before start, stop idempotent and final,
  no status on stop); grouped requests and every type decoded with the exact update fields;
  gap bridging and word limit; requested subset only; per-point decode failure; end code (block
  Bad with native status, not retried, cycle continues, stays Connected); timeout retried, then
  cycle ended with all remaining points Bad, Disconnected, recovery; single timeout recovered
  within the cycle; retry pause on the injected clock and poll grid kept; socket failure closes
  and reopens; open and factory failures; backoff sequence (1 s, 4 s, 8 s, 16 s, capped, back on
  the grid); partial failure is not a failed cycle; reopen after unanswered cycles (before every
  further cycle until an answer, an answer resets the count, end codes never reopen, disabled with
  0, a failed reopen is reported and retried); two cases over real UDP with `FinsUdpClient`
  against the fake PLC peer (polling; a reopened socket after an unanswered cycle).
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

**Test harness and GoogleTest.** The FINS module includes a dependency-free local test harness
so its codec, client and source tests can run independently of the full gateway build.
The seven harness-based tests can also be moved to GoogleTest if desired, while maintaining
standalone coverage. The macros were kept one-to-one with GoogleTest
so the move is mechanical: `FINS_TEST(S, N)` → `TEST(S, N)`, `CHECK(c)` → `EXPECT_TRUE(c)`,
`CHECK_EQ`/`CHECK_SAME` → `EXPECT_EQ`, `REQUIRE(c)` → `ASSERT_TRUE(c)`, drop `FINS_TEST_MAIN()`
(link `GTest::gtest_main`) and the `fins_test_harness.hpp` include. The fakes
(`fake_fins_peer.hpp`, `scripted_fins_client.hpp`, `fins_source_test_support.hpp`) do not depend
on the harness.

Since step 5, the gateway executable is also tested against the Python FINS/UDP simulator as a
separate process (§14). Not covered yet: behavior under real packet loss/reordering on a network,
and any real PLC.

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

- **Reopen after unanswered cycles** (step 5 fix, §14.4 finding 1): once
  `FinsSourceOptions::reopen_after_unanswered_cycles` (default 3, 0 = never) consecutive cycles got
  no answer at all (timeout or send failure; an end code or a malformed response is an answer and
  resets the count), the client is closed and reopened before every further cycle until the PLC
  answers. `FinsUdpClient::open()` resolves the host name and binds a new socket, so a PLC whose
  name now points to another address is found again. Each reopen reports `Connecting`, then
  `Connected` or `Disconnected`, like the reopen after a socket failure.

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
(3 failed cycles, 1 s doubling to 60 s, jitter 0.2), the reopen after 3 unanswered cycles and the
first SID.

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
Compose demo and a FINS simulator (both step 5, §14).

## 13. Verification and remaining work

The FINS/UDP codec, client, DM decoders, acquisition source, YAML loader and runtime integration
are covered by standalone CTest and gateway GoogleTest suites. The standalone module has seven
CTest targets and the gateway includes additional FINS integration coverage.

To check the implementation in a normal development environment:

```bash
scripts/fins/standalone-check.sh --sanitizers
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DGATEWAY_WARNINGS_AS_ERRORS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Consult the current GitHub Actions runs for authoritative build, sanitizer and formatting
results against the pinned dependencies. The local validation environment and dependency
versions can differ from CI.

Remaining engineering work:

- Optional migration of the seven standalone-harness tests to GoogleTest.
- Hardware validation of routing, node assignment, read limits, register mappings and 32-bit
  word order against authorized CJ2H/CJ2M equipment.
- Documentation and release verification before declaring production readiness.

## 14. Simulator, demo and process-level validation (step 5)

Step 5 validates the FINS acquisition through a separate simulated PLC process and the complete
telemetry pipeline (FINS/UDP → gateway → MQTT → subscriber). No gateway code changed in this step.

### 14.1 Components

| Component | Content |
| --- | --- |
| `fins-simulator/` | Python standard-library FINS/UDP server (asyncio, no runtime dependency), same structure as the Modbus simulator: settings from `FINS_SIM_*` / flags, JSON or text logs, a deterministic DM model of one press (D29001..D29013, all six gateway data types, both word orders), strict JSON fault scenarios reloadable with SIGHUP, a read-only probe client and a health check doing a real FINS read. README: protocol behavior, register map, scenario format |
| `fins-simulator/tests/` | pytest, 205 tests: settings, model, request handling (byte-exact against `TEST_VECTORS.md` fixtures A/B), fault scenarios, a Python mirror of the gateway's acceptance rules (§3) checking the fault → diagnostic table, the UDP server, and the simulator as a process (signals, reload, exit codes). CI job `fins-simulator` (with `-X dev -W error`) also builds the image and waits for its health check |
| `configs/gateway.fins.demo.yaml` | The demo configuration: ten points in two read blocks (D29001+8, D29010+4). GoogleTest `FinsConfig.LoadsTheFinsDemoFile` |
| `compose.fins.yaml` | Demo: simulator + gateway + Mosquitto; `IEG_FINS_SCENARIO` selects a bundled scenario |
| `scripts/compose-fins-smoke-test.sh` | CI job `compose-demo-fins`: topics and values, an end code fault loaded at runtime and removed again, a paused (silent) PLC, a simulator container recreated with another IP address, a Mosquitto restart, clean SIGTERM stops of gateway and simulator, no rejected (non-read) command |
| `scripts/fins/process-integration-test.sh` | The gateway executable, the simulator and Mosquitto as local processes (no Docker, no root), ~80 s; CTest `fins_process_integration` (label `integration;fins`), so the GCC/Clang × Debug/Release jobs and both sanitizer jobs run it. Skips (77) without mosquitto, mosquitto-clients, a C compiler or Python ≥ 3.12 unless `IEG_REQUIRE_INTEGRATION=1` |
| `scripts/fins/telemetry_check.py` | The payload contract shared by both scripts: `validate` (asset, tag, unit, protocol, quality, null source timestamp, value and JSON type per point), `consistency` (the points of one read come from one simulator tick: heartbeat phase ⇔ running/alarm bits ⇔ motor power; pressure ⇔ cycle time ⇔ ram position; no counter going backwards except after a simulator restart), `fresh`, `silent` |

### 14.2 Simulator behavior and its limits

The simulator answers like the subset of a CJ2 built-in Ethernet port the gateway uses: responses
mirror the request's route with ICF `0xC0` and the request's SID, come from the FINS port, and
carry the two-byte end code; unmapped DM words read as 0; requests for another network/node/unit,
responses and datagrams without a command are not answered; ICF bit `0x01` suppresses the answer;
an optional fixed response port mimics an Ethernet unit that does not answer to the request's
port. It is strictly read-only: every command except Memory Area Read of DM words gets a "not
supported" end code and never changes memory. Its nonzero end codes (`0x0401`, `0x1001`,
`0x1002`, `0x1101`, `0x1103`, `0x1104`, `0x110B`, `0x110C`) are simulator conventions chosen after
the W342 end-code groups, not a claim about a device. Requests from the health check's source node
(`FINS_SIM_HEALTHCHECK_NODE`, automatically 254) are never faulted and never reach the scenario's
rule counters, so Docker's health probes do not consume a scenario before the gateway starts
(finding 6). **The simulator is built from the project's
own protocol notes, so passing against it shows that the gateway implements those notes
consistently; it is not evidence of interoperability with a real PLC** (§8 items 4–7 stay open).

### 14.3 What the process-level test establishes

| Behavior (design section) | How it is observed |
| --- | --- |
| Read planning (§11) | Every request on the wire (simulator request log) is `01 01` for D29001+8 or D29010+4; no other command, no other range, over ~200 requests |
| SID handling (§3) | SIDs strictly consecutive per simulator run, across retries, faults and a SIGSTOP backlog; every immediate retry carries the next SID |
| Decoding (§9) | All ten values match the register map; per-read consistency proves bit 0/1/15 extraction, int16 sign and scale, uint32 low-word-first (seen crossing 65535 → 65536), int32 high-word-first with sign, float32 in both word orders |
| End codes (§4, §11) | End code `0x1103` on one block: exactly its five points stop, each counted with `last_status=0x00001103 diagnostic="fins_end_code_0x1103"`; the other block continues; the source stays `Connected` |
| Decode failure (§9) | A NaN float32: only that point stops (`decode_non_finite_value`, `last_status=none`) |
| Malformed responses (§3) | Truncated / trailing bytes: `malformed_response`, not retried, still `Connected`, other reads succeed |
| Foreign datagrams (§3) | Wrong SID, route, command echo, ICF and sender: each discarded with its own reason, visible in the `Disconnected` detail (`discarded 1 datagram(s), last: sid_mismatch` …), then recovery |
| Retry (§10) | One lost response and one response later than the timeout are absorbed by the immediate retry: no failed point, no disconnection; duplicated responses are drained |
| Silent PLC and backoff (§11) | SIGSTOP: `Disconnected` with `timeout`; SIGCONT: the late backlog is discarded, fresh data, `Connected` |
| PLC restart | A new simulator process on the same port: recovery without gateway restart (UDP needs no reconnect); counters restart, which the consistency check accepts only together with a heartbeat reset |
| Response port (§5, §8 item 2) | A PLC answering to a fixed port works with `local_port` set to it and times out with an ephemeral port |
| Node addressing (§5) | A wrong `plc.node` is never answered (`request_ignored reason=destination_mismatch`), nothing is published |
| Address change behind the host name (§11, reopen) | The gateway polls `fins-plc`; the simulator moves from 127.0.0.1 to 127.0.0.2 and the name follows (test-only `LD_PRELOAD` resolver `scripts/fins/hosts_override.c`, which reads a hosts file on every lookup; no root or namespaces, so it runs on every CI job, sanitizers included): `Disconnected`, then the reopened socket reaches the new address and data flows again. The Compose smoke test does the same with a recreated simulator container that gets another IP address |
| Pipeline | Every payload over the whole run is valid and consistent; the gateway stops on SIGTERM with exit code 0 |

### 14.4 Findings

1. **Host names were resolved only when the UDP socket was opened (fixed).**
   `FinsUdpClient::open()` resolves `host`, but `OmronFinsSource` reopened the client only after
   socket failures, not after timeouts. If the name started pointing to another address while
   the gateway ran (in Compose: a recreated simulator container gets a new IP address), the
   gateway polled the old address indefinitely. Fix: the reopen after unanswered cycles (§11).
   Tests: five `fins_source_tests` cases (four of them fail without the fix), phase 11 of the
   process-level test and the recreation phase of the Compose smoke test (both fail with the
   previous gateway binary: no fresh data after the address change).
2. The `Disconnected` detail names the reason of the last discarded datagram; the process test
   confirms it for all five kinds of foreign datagram. It is the quickest way to tell a wrong
   node or port configuration from a silent PLC (RUNBOOK section 13).
3. The gateway issues exactly two requests per poll for the demo map; fault rules of the
   simulator that count requests (`every: 2`) therefore always hit the same block. The bundled
   `malformed.json` uses odd strides, and the simulator README explains it.
4. All shell scripts under `scripts/` and `bench/` were stored without the executable bit
   (`100644`) in the repository snapshot used for this step, while CI, other scripts and the docs
   call them by path: six CI steps, the sanitizer script's prerequisite check and
   `standalone-check.sh --offline` failed with exit code 126. Every file there with a shebang is
   now `100755`, and the CI job `scripts` fails if one is committed without it (it also runs
   shellcheck on all tracked shell scripts). Sourced helpers (`scripts/lib/`) and
   `scripts/fins/telemetry_check.py` (always run through `python`) have no shebang and stay
   `100644`.
5. shellcheck found a quoting bug in `scripts/compose-smoke-test.sh` (MVP 1): f-strings with
   `data['asset']` inside the single-quoted bash string reached Python as `data[asset]`, so a
   payload mismatch crashed the validator (`KeyError`/`NameError`) instead of listing the
   problems. Fixed (double quotes, as in the MVP 2 script).
6. **Docker health probes consumed the fault scenarios (fixed).** The image's health check is a
   real FINS read and went through the fault rules: with `IEG_FINS_SCENARIO=misrouted`, the
   probes during `docker compose up --wait` used up all ten faults before the gateway started, so
   the gateway saw none, and the periodic probe shifted `count`/`every` sequences at runtime.
   Requests of the health check node now bypass the rules and their counters (simulator tests
   `test_health_*`, including the reproduction as a process test).
7. **The address-change test needed user namespaces (fixed).** Phase 11 first used an
   unprivileged user and mount namespace for a private `/etc/hosts`, which Ubuntu 24.04 may
   restrict (AppArmor), so it could have been skipped in CI while the test passed. It now uses a
   test-only `LD_PRELOAD` resolver and runs unconditionally (under ASan the preloaded library
   precedes the ASan runtime; only that gateway process sets `verify_asan_link_order=0`).
