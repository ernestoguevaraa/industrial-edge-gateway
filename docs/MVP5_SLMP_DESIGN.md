# MVP 5 — Mitsubishi SLMP (3E binary, TCP) read-only acquisition (design and status)

**Status: all 5 steps implemented; delivery audit in §14.** Read-only D-register acquisition
over SLMP 3E binary/TCP is configurable, integrated into the runtime and validated end to end
against a PLC simulator. It is **not** validated against a real Mitsubishi PLC (§14.6).
- Step 1: the read-only `SlmpTcpClient` (SLMP 3E binary frames, Device Read `0401`/`0000` of D
  words over one TCP connection), its codec and error vocabulary, and a standalone build.
- Step 2: the D-register value decoders, the retry/reconnect/backoff policy and the
  `MitsubishiSlmpSource` acquisition source (`IAcquisitionSource`).
- Step 3: the `slmp:` YAML section and the runtime integration. Each device becomes one source
  of the gateway, and its points are published over MQTT with `"protocol": "slmp_tcp"`.
- Step 4: a standard-library Python SLMP PLC simulator (`slmp-simulator/`) and process-level
  end-to-end tests, in which the real gateway executable, a real Mosquitto broker and the
  simulator run as independent processes.

Configurations without an `slmp` section behave exactly as before.
No external SLMP/MC protocol library is used, and nothing here has been tested against a real
Mitsubishi PLC.

Protocol notes and their evidence levels: [references/mitsubishi-slmp](references/mitsubishi-slmp/README.md).
Where the SLMP Reference Manual (SH-080956ENG) or the applicable PLC/module manual contradicts
this document, the manual governs.

| Step | Content | State |
| --- | --- | --- |
| 1 | `SlmpTcpClient`: TCP byte-stream framing, 3E binary header and routing, Device Read `0401`/`0000`, device code D `0xA8`, end-code and length validation, timeouts, connection-loss handling; standalone build | **Done (§1–§8)** |
| 2 | Register decoding (bool bit, uint16/int16, uint32/int32/float32 with explicit word order, scaling) and acquisition: `MitsubishiSlmpSource` (`IAcquisitionSource`) with read planning, polling, retry/reconnect/backoff, status | **Done (§9–§11)** |
| 3 | YAML configuration (`slmp:` section) and runtime integration (`make_gateway_runtime()`, MQTT telemetry with protocol `slmp_tcp`) | **Done (§12)** |
| 4 | Automated validation against a PLC simulator (standard-library Python SLMP 3E server, process-level tests) | **Done (§13)** |
| 5 | Final review for delivery: CI integration, dependency, Docker/health and documentation audit, final integration script | **Done (§14)** |

## 1. Place in the architecture

The module follows the Modbus TCP (MVP 2) and Omron FINS (MVP 4) layering one to one:

```text
FINS (MVP 4)                                  SLMP (MVP 5)
--------------------------------------------  ---------------------------------------------------
fins/fins_frame.hpp     pure encode/classify  slmp/slmp_frame.hpp      pure encode/classify  (step 1)
fins/fins_client.hpp    IFinsClient, errors   slmp/slmp_client.hpp     ISlmpClient, errors   (step 1)
fins/fins_udp_client    POSIX UDP             slmp/slmp_tcp_client     POSIX TCP             (step 1)
fins/dm_decoder         value decoding        slmp/register_decoder    value decoding        (step 2)
fins/retry_policy       retry/backoff         slmp/retry_policy        retry/reconnect/backoff (step 2)
fins/dm_read_plan       read planning         slmp/d_read_plan (private) read planning       (step 2)
fins/omron_fins_source  IAcquisitionSource    slmp/mitsubishi_slmp_source IAcquisitionSource (step 2)
```

- `gateway_slmp_protocol` (`slmp_frame.cpp`, `slmp_client.cpp`): request encoding (the only
  command encoder is `encode_d_read_request`, so no write or arbitrary command can be built),
  request validation, response header and data classification, the error vocabulary and the
  transport-neutral `ISlmpClient` interface. No I/O.
  Since step 2 it also holds the value decoders (`register_decoder.cpp`) and the
  retry/reconnect/backoff policy (`retry_policy.cpp`).
- `gateway_slmp_tcp` (`slmp_tcp_client.cpp`): `SlmpTcpClient`, one IPv4 TCP connection.
- `gateway_slmp_source` (`mitsubishi_slmp_source.cpp`, `d_read_plan.cpp`): `MitsubishiSlmpSource`.
- Public headers expose no socket or third-party type (ADR-002), so a fake `ISlmpClient` can
  replace the real client in the step-2 source tests.
- Dependencies: the C++20 standard library and POSIX sockets only. `cmake/SlmpDependencyGuard.cmake`
  (CTest `slmp_dependency_guard`) fails if any SLMP file includes anything else. The only project
  headers outside the module it may include are the same four header-only, std-only ones that the
  FINS module uses (`ieg/acquisition/acquisition_source.hpp`, `ieg/domain/telemetry.hpp`,
  `ieg/domain/data_quality.hpp`, `common/backoff.hpp`). The guard scans those too.

## 2. Wire format implemented (3E binary)

All multi-byte fields are **little-endian** (unlike FINS). They are assembled with shifts, so
the result does not depend on the CPU's byte order.

Request (21 bytes). **Fixture A** reads D100..D109 from the connected station's CPU with
monitoring timer `0x0010`:

```text
SUBHDR NET STN MODULE-IO MD  LENGTH | TIMER  CMD    SUBCMD HEAD-DEVICE DEV COUNT
50 00  00  FF  FF 03     00  0C 00  | 10 00  01 04  00 00  64 00 00    A8  0A 00
```

- Subheader `50 00`. Routing: network, station, module I/O (LE), multidrop (`SlmpRoute`,
  defaults `00`/`FF`/`03FF`/`00` = the connected station's own CPU).
- Request data length `12` = timer (2) + command (2) + subcommand (2) + device (3) + code (1) +
  count (2).
- Monitoring timer in units of 250 ms (configured, never 0). Command `0401` (Device Read),
  subcommand `0000` (word units; Q/L-compatible 3-byte device number and 1-byte device code),
  head device number (3 bytes LE), device code `A8` (D), number of points (LE).

**Fixture B** (routed request, 3-byte head device, maximum count): network `01`, station `02`,
module I/O `03E0`, multidrop `05`, timer `0004`, D`0x123456`, 960 points:

```text
50 00 01 02 E0 03 05 0C 00 04 00 01 04 00 00 56 34 12 A8 C0 03
```

Response: subheader `D0 00`, the request's routing echoed, response data length (LE, counts
everything after it), end code (LE), then either `2 * count` bytes of words (LE each) or, for a
nonzero end code, 9 bytes of error information (routing of the failed request, command,
subcommand). Success for 2 words `0x0001, 0x1234`:

```text
D0 00 00 FF FF 03 00 06 00 | 00 00 | 01 00 34 12
```

Failure with end code `0xC051` and error information:

```text
D0 00 00 FF FF 03 00 0B 00 | 51 C0 | 00 FF FF 03 00 01 04 00 00
```

## 3. TCP stream handling and response acceptance

TCP is a byte stream, so one `recv()` is never treated as one frame. For each request the client:

1. **Checks that the connection is idle** (non-blocking `poll`/`recv(MSG_PEEK)`): if the PLC has
   closed the connection, the result is `ConnectionClosed`. If any byte is pending, it can only be a
   late or unsolicited response, and the result is `MalformedResponse`. In both cases the connection
   is closed and **nothing is sent**.
2. Sends the 21-byte request completely (`send(MSG_NOSIGNAL)` loop; partial sends continue).
3. Receives **exactly 9 bytes** (the header), from as many segments as needed.
4. Validates the header before reading further:

   | # | Check | Failure → issue |
   | --- | --- | --- |
   | 1 | Subheader `D0 00` | `bad_subheader` |
   | 2 | Network, station, module I/O and multidrop equal the request's | `route_mismatch` |
   | 3 | Data length ≥ 2 (an end code fits) | `data_length_too_small` |
   | 4 | Data length ≤ max(2 + 2·count, 2 + 9) | `data_length_too_large` (decided at once; the announced bytes are never awaited) |

5. Receives **exactly the announced data length** (never more: the next frame is not touched).
6. Classifies the data: nonzero end code → `EndCode` (raw code kept; the 9-byte error
   information is decoded when present and only added to the detail text; any length is
   accepted because the frame boundary is already known). End code 0 → the length must be
   exactly `2 + 2·count` (`length_mismatch` otherwise), then the words are decoded.

One deadline (`timeout`) covers steps 2–5 and is fixed when the request starts.

**Correlation and connection policy.** 3E frames have no serial number (4E frames do; see
§8), so a response can only be matched to its request by order. The client therefore keeps the
stream in lock-step. Any failure that may leave response bytes unread, or that shows the stream
is out of step, **closes the connection**. The client never reconnects by itself; the owner (the
step-2 source) calls `open()` again, following its own backoff.

| Outcome | Connection afterwards |
| --- | --- |
| Success | open |
| `InvalidRequest` (nothing sent) | open |
| `EndCode` (frame consumed completely) | open |
| `Timeout`, `MalformedResponse`, `ConnectionClosed`, `SendFailed`, `ReceiveFailed` | **closed** (`stats().connection_losses` + 1) |

## 4. Errors

| Kind | Diagnostic | When | I/O happened? |
| --- | --- | --- | --- |
| `InvalidRequest` | `invalid_request` | count 0, above the per-read limit, `start + count - 1` beyond the 24-bit device field, outside the configured D area | no, nothing sent |
| `NotOpen` | `not_open` | read before `open()`, after `close()` or after a failure closed the connection | no |
| `ConnectFailed` | `connect_failed` | resolution (IPv4), `socket()`, refused, connect timeout (`system_errno` = `ETIMEDOUT`) | connect only |
| `SendFailed` | `send_failed` | `send()` OS error (`system_errno` kept) | attempted |
| `ReceiveFailed` | `receive_failed` | `poll()`/`recv()` OS error, e.g. connection reset | yes |
| `ConnectionClosed` | `connection_closed` | orderly close by the PLC: while idle, before or in the middle of a response (detail: bytes received of expected) | maybe |
| `Timeout` | `timeout` | request not sent or response not complete before the deadline (detail: bytes received of expected) | yes |
| `MalformedResponse` | `malformed_response` | a §3 header check failed, wrong success length, or unsolicited bytes before a request (detail includes the header in hex) | yes (or nothing sent, for unsolicited bytes) |
| `EndCode` | `slmp_end_code_0xNNNN` | nonzero end code; `SlmpError::end_code` keeps the raw 16-bit value. No textual meaning is invented: it depends on the PLC/module manual | yes |

`SlmpError::request_sent` (added in step 2) records whether any byte of the request reached the
connection. It is false for `InvalidRequest`, `NotOpen` and every failure of the idle check (a
stale connection: closed, reset or unsolicited bytes). It is true for everything after the send
started (a partial send counts as sent). The retry policy uses it (§10).

The client never retries. `SlmpClientStats` counts connects, connect failures, sent requests,
accepted responses, timeouts, malformed responses, end-code errors and connection losses.

## 5. Configuration (`SlmpTcpClientOptions`)

Validated at construction (`std::invalid_argument` listing every problem):

| Option | Default | Rule |
| --- | --- | --- |
| `host` | — | non-empty; resolved IPv4-only at `open()` (blocking `getaddrinfo`; prefer an IP address) |
| `port` | — (0 rejected) | 1..65535. SLMP has no standard port: it is set in the PLC's Ethernet/open settings |
| `route` | `00`/`FF`/`03FF`/`00` | any byte values (the PLC validates routing and answers with an end code) |
| `monitoring_timer` | 4 (1 s) | 1..65535 units of 250 ms; 0 ("wait indefinitely") is rejected |
| `connect_timeout` | 1000 ms | 1..60000 ms |
| `timeout` | 1000 ms | 1..60000 ms, per request (send + complete response) |
| `limits.max_words_per_read` | 960 | 1..960 (hard cap `kMaxWordsPerRead`, the SLMP bound for 0401/0000 word access) |
| `limits.d_area_words` | 8000 | 1..16777216; reads must end within `D0..D(d_area_words-1)` |

## 6. Build

Standalone (no FetchContent, no third-party package, no network):

```bash
cmake -S standalone/slmp -B build-slmp        # warnings are errors by default here
cmake --build build-slmp --parallel
ctest --test-dir build-slmp --output-on-failure   # 7 tests, label "slmp"

# Everything at once: direct g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror, the CMake build +
# CTest, FetchContent/link checks; optionally sanitizers and no network at all.
scripts/slmp/standalone-check.sh [--offline] [--sanitizers] [build-dir]
```

Main build: `gateway/CMakeLists.txt` includes the same `cmake/SlmpTargets.cmake`, so the SLMP
libraries are built with the project warnings and the SLMP tests are ordinary CTest tests of the
full suite (label `slmp`), which the existing CI `ctest` step runs. Like FINS, the SLMP tests use a
tiny local harness (`tests/slmp/slmp_test_harness.hpp`, a renamed copy of the FINS one, so
neither module depends on the other) instead of GoogleTest. The move to GoogleTest is the same
mechanical one as described for FINS.

## 7. Tests

- `slmp_frame_tests` (14 cases): fixtures A and B byte-exact; only 24 bits of the head device
  encoded; request validation (zero count, configured and hard limits, D area bound, 24-bit
  overflow); header checks for every routing byte, subheader, data length too small/too large
  (including the high byte) and truncation; maximum data length covering error information;
  little-endian word decoding and the two's-complement view; end code with and without standard
  error information; wrong lengths and an undersized output buffer never touch the output;
  complete-frame truncation and trailing bytes; stable names and diagnostics; result accessors.
- `slmp_tcp_client_tests` (20 cases), run against an in-process fake PLC on 127.0.0.1
  (`fake_slmp_server.hpp`: real TCP, requests framed by their length field, scripted responses
  built byte by byte independently of the codec):
  - request bytes on the wire, several reads on one connection, routing and monitoring timer sent
    and echo-checked, 960-word read, host-name resolution;
  - reassembly of a response sent one byte per segment, and of one split inside the length
    field and inside a word;
  - an end code (with and without error information) keeps the connection open and the next
    read succeeds on it;
  - five malformed responses (request subheader echoed, other station, data length 1, announced
    length larger than any answer, one word short), each closing the connection without waiting
    for announced bytes;
  - a duplicated response detected before the next request (nothing sent, connection closed,
    reopen recovers);
  - a timeout with no answer and one with a partial answer (bounded time, connection closed,
    `NotOpen` until reopened, reopen recovers);
  - peer close while idle, before a response and in the middle of one;
  - connection refused, connect timeout against a listener with a full backlog, and an
    unresolvable `.invalid` host;
  - invalid requests rejected before any I/O with the connection kept; read without open, close
    idempotence, reopen; option validation that lists every problem.
- `slmp_decoder_tests` (12 cases, step 2): every type; both word orders; all 16 bits;
  two's-complement edges for int16/int32; float32 values, −0.0 and a subnormal, with ±inf and NaN
  (quiet and signalling) rejected; scaling (scale 1 gives a double, negative scales, an overflowing
  result is rejected); option validation; range against the limits (default D0..D7999, 24-bit top,
  a 32-bit point needing two words per read); block bounds, including addresses above 16 bits; a
  response frame decoded end to end through codec and decoder; stable names.
- `slmp_retry_policy_tests` (17 cases, step 2): classification of every error kind, with and without
  `request_sent`; only listed end codes repeated, within bounds; a stale-connection reconnect that is
  independent of `max_attempts` and limited to one per read; policy validation; worst-case
  duration; backoff (threshold, doubling, cap, no overflow, never faster than polling). The retrying
  read is tested with the fake client: success, stale connection reopened and the read repeated,
  only one immediate reconnect, failed reconnect, no reopen callback, timeout not repeated, listed
  end code repeated and exhausted, unlisted end code, invalid request, and stop during either wait.
  It is also tested over real TCP against a peer that closes the connection after every answer:
  three reads, no failure.
- `slmp_read_plan_tests` (6 cases, step 2): contiguous merge in address order, overlapping points,
  gap bridging up to `max_gap_words` exactly, the word limit without cutting a 32-bit point
  (960 versus 961 words), 24-bit addresses, and the poll grid.
- `slmp_source_tests` (20 cases, step 2), with a manual clock and a thread-safe fake PLC
  (`slmp_source_test_support.hpp`, whose client follows the real client's connection contract):
  - configuration and `start()` validation: the port is required, D range default and
    configured, all problems listed, single start, stop semantics;
  - grouped requests and every type decoded, with the exact update fields; the connection kept
    across cycles; gap bridging and word limit; addresses above 16 bits; requested subset only;
    per-point decode failure;
  - end code: the block is Bad with native status, the connection is kept, the cycle continues;
    a listed end code is repeated after a pause on the injected clock while the poll grid is kept;
  - timeout: not repeated, the cycle ends with all remaining points Bad, Disconnected, and the
    source reconnects at the next cycle;
  - malformed response, or close or reset during a request: the cycle ends, reconnect;
  - stale connection reopened within the cycle (no Bad update, no Disconnected, no backoff);
    a failed immediate reconnect ends the cycle;
  - connect and factory failures; reconnect backoff sequence (grid, 4 s, 8 s, 16 s, capped, back
    on the grid); jitter bounds, including the poll-interval floor; a partial failure is not a
    failed cycle;
  - two cases over real TCP with `SlmpTcpClient`: three cycles on a single connection, and a PLC
    that closes the connection after every response, with no update lost and no Disconnected.
- `slmp_dependency_guard`: include whitelist for every SLMP file and the four permitted
  std-only project headers.

Deliberate mutations make tests fail:
- step 1: big-endian decoding, skipped route check, skipped idle check, keeping the connection
  after a malformed response, no reassembly;
- step 2: no immediate reconnect, timeout repeated at once, end code ending the cycle,
  Connected reported on TCP connect, idle-check errors marked as sent, word order inverted,
  gap limit off by one, unlimited reconnects, no jitter floor.

Two step-2 mutants survive, by design. One marks a zero-byte send failure as sent: this cannot be
provoked deterministically, because the idle check catches a dead peer first. The other gives
non-end-code failures a native status: under the client contract only `EndCode` errors carry an
end code, so it behaves identically.

Not covered: behavior on a real network (congestion, RST from middleboxes) and any real PLC
(§14.6).

## 8. Decisions and open points

Confirmed by the project owner after step 1 (TCP port required; D0..D7999 default with a
configurable range; 960 words per read; monitoring timer 1 s in 250 ms units; strict routing
validation; reconnection under the acquisition source's control). Decided for step 1 (project
engineering judgments, revisit on hardware):

1. **3E, not 4E.** 4E adds a serial number that would allow correlation, but the scope is 3E.
   Lock-step plus closing the connection on any doubt gives the same safety for one outstanding
   request.
2. **Strict routing echo.** A response whose routing differs from the request is malformed.
   Confirm on hardware that routed requests (other network/station) are echoed unchanged.
3. **No default port.** It must be configured explicitly.
4. **Limits.** 960 words per read is the SLMP upper bound for word access with 0401/0000. The
   default D area of 8000 words (D0..D7999) is the smallest factory default among the referenced
   families (iQ-F). Q/L CPUs commonly default to 12288, and the real range is a PLC parameter,
   so configure `d_area_words` per PLC. A read outside the PLC's range is answered with an
   end code anyway.
5. **Monitoring timer default 1 s**, the same as the default request timeout.

Still open (verify against SH-080956ENG and the installed equipment):

6. Which end codes are transient and worth an immediate retry (`retryable_end_codes`; by default,
   none).
7. The PLC's behavior on TCP: idle-connection timeouts (KeepAlive/alive-check settings in the
   open settings), maximum number of simultaneous connections, and whether a new connection is
   accepted immediately after the client drops one.
8. The word order of 32-bit values in the plant's PLC programs (MELSEC commonly stores the low
   word at the lower address, but this must be confirmed per register map; `word_order` is
   required for every 32-bit point).

## 9. D-register value decoders (step 2)

`ieg/slmp/register_decoder.hpp` turns raw D words into `domain::TelemetryValue`. It uses the same
data convention as the Modbus and FINS decoders, so all protocols publish identical value types
and the YAML (step 3) uses the same vocabulary:

| Type | Words | Published value (no scale) | Options |
| --- | --- | --- | --- |
| `bool` | 1 | bit `bit` (0 = LSB .. 15) of D`address` | `bit` required; no `word_order`, no `scale` |
| `uint16` / `int16` | 1 | `std::uint64_t` / `std::int64_t` (two's complement) | optional `scale` |
| `uint32` / `int32` | 2 | `std::uint64_t` / `std::int64_t` | `word_order` required; optional `scale` |
| `float32` | 2 | `double` (IEEE 754 binary32; NaN/±inf rejected) | `word_order` required; optional `scale` |

- `word_order`: `high_word_first` means D`address` holds bits 31..16, and `low_word_first` means
  D`address` holds bits 15..0. There is **no default**. MELSEC 32-bit instructions (e.g. `DMOV`)
  store the low word at the lower address, which is `low_word_first`, but the order belongs to each
  PLC program and must come from its register map.
- The byte order inside a word is not configurable: SLMP binary transfers every word
  little-endian and the codec already returns 16-bit values.
- `scale` (finite, nonzero): the value is published as `double(raw) * scale`. A non-finite result
  is an error.
- `RegisterPoint::address` is a 24-bit D number (`std::uint32_t`, 0..0xFFFFFF). 
  `validate_point_range()` checks every word of the point against the client's `DReadLimits`
  (default D0..D7999, configurable `d_area_words`). A 32-bit point also needs
  `max_words_per_read` ≥ 2.
- Errors (`DecodeError`, diagnostic `decode_<name>`): `insufficient_data`, `invalid_word_order`,
  `invalid_bit`, `invalid_scale`, `non_finite_value`. Option errors are reported before data
  errors. Nothing is clamped or guessed.

## 10. Retry, reconnect and backoff policy (step 2)

`ieg/slmp/retry_policy.hpp`. The client never retries or reconnects (§3). This policy says what the
acquisition source does instead. Because TCP retransmits by itself and the client closes the
connection whenever the stream may be out of step, a timeout is **not** repeated at once, unlike
FINS/UDP.

| Error kind | Class | Action |
| --- | --- | --- |
| `InvalidRequest` | `request` | `abandon` (only this block; cannot happen for validated points) |
| `NotOpen`, `ConnectFailed` | `connection` | `reconnect` (end the cycle) |
| `SendFailed`, `ReceiveFailed`, `ConnectionClosed` | `connection` | `reconnect_now` if `!request_sent`, else `reconnect` |
| `Timeout` | `no_response` | `reconnect` |
| `MalformedResponse` | `protocol` | `reconnect_now` if `!request_sent` (unsolicited bytes while idle), else `reconnect` |
| `EndCode` | `plc_reported` | `retry_now` if a `retryable_end_codes` rule matches, else `next_cycle` (connection kept) |

- **`reconnect_now` (stale connection).** The connection was found dead before anything was sent,
  typically because the PLC closed it after its idle or alive-check time. Reopening and repeating
  the read costs no PLC load and loses no data. It is limited to one reconnect per read
  (`kMaxStaleReconnectsPerRead`) and does not count against `max_attempts`. If the reopen fails,
  its `ConnectFailed` error ends the cycle. Without this, a poll interval longer than the PLC's
  idle timeout would fail every other cycle.
- **`retry_now`** repeats on the same connection after `retry_delay`, up to `max_attempts`
  requests that reach the PLC. By default no end code is listed (this module ships no vendor
  end-code table). Rules are `{mask, value}`. A rule matching `0x0000` is rejected.
- **`reconnect`** ends the cycle: the remaining points are Bad and the connection is reopened at the
  start of the next cycle.
- **Backoff.** A cycle without any successful block, including one whose connect failed, is a failed
  cycle. After `failed_cycles_before_backoff` (3) consecutive failed cycles, the next poll, and so
  the next reconnect, waits `max(poll_interval, min(backoff_initial · 2^(n−3), backoff_max))`
  (1 s doubling to 60 s). It is jittered by a factor in [1 − 0.2, 1] and never shorter than the
  poll interval. One successful block resets the count.
- `read_d_words_with_retry(client, start, out, policy, wait, reopen)` applies all of this. The
  source passes an interruptible `wait` (injected clock) and a `reopen` callback that reports the
  status and calls `open()`, so reconnection stays under the source's control.

| `RetryPolicy` field | Default | Rule |
| --- | --- | --- |
| `max_attempts` | 2 | 1..5; only listed end codes are repeated |
| `retry_delay` | 100 ms | 0..5000 ms |
| `retryable_end_codes` | none | mask nonzero, value within the mask, must not match 0x0000 |
| `failed_cycles_before_backoff` | 3 | ≥ 1 |
| `backoff_initial` / `backoff_max` | 1 s / 60 s | 0 < initial ≤ max ≤ 1 h |

## 11. `MitsubishiSlmpSource` (step 2)

`ieg/slmp/mitsubishi_slmp_source.hpp`: one `IAcquisitionSource` per PLC connection. Its structure
is the same as `OmronFinsSource`: one worker thread owns the client and invokes every callback,
serialized, with an injectable client factory and clock.

**Configuration** (`SlmpSourceConfig`): `source_id`, `client` (`SlmpTcpClientOptions`: host,
required port, route, monitoring timer, timeouts, limits), `poll_interval` (default 1 s), and
`points` (`{locator, RegisterPoint}`). `SlmpSourceOptions`: `retry` (§10), `backoff_jitter` (0.2),
`jitter_seed`, `max_gap_words` (0). The constructor validates everything and lists every problem:
- empty source ID, no points, empty or duplicate locators;
- point options, and the D range against the client's limits;
- a non-positive poll interval, or `timeout > poll_interval`;
- client options (e.g. port 0), the retry policy, and jitter outside [0, 1).

**Read planning** (`src/slmp/d_read_plan.*`): points sorted by address. A point joins the current
block if it overlaps it, or starts at most `max_gap_words` words after its end, and the block
stays within `max_words_per_read` (≤ 960). With the default `max_gap_words = 0`, no word is read
that no point covers.

**Cycle**: every block once, strictly sequentially on one connection, each through
`read_d_words_with_retry()`. Cycles run on the fixed grid `previous + poll_interval`; overrun
slots are skipped.

| Block outcome | Points of the block | Rest of the cycle | Connection | Status |
| --- | --- | --- | --- | --- |
| Success | Good, or Bad `decode_<error>` per point | continues | kept | Connected |
| End code (after listed repetitions) | Bad, `native_status` = end code, `slmp_end_code_0xNNNN` | continues | kept | Connected (the PLC answered) |
| Stale connection, reconnect succeeds | as the repeated read | continues | new | Connecting ("reconnecting after …"), then Connected |
| Timeout, malformed response, close or reset during the request, failed reconnect | Bad with the diagnostic | all remaining blocks Bad with the same diagnostic; the cycle ends | closed; reopened at the next cycle | Disconnected "`<diagnostic>: <detail>`" |
| Invalid request (cannot occur for validated points) | Bad, `invalid_request` | continues | kept | unchanged |

- Updates never carry a value for a failure and never repeat an old value. `source_timestamp` is
  always empty. `native_status` is set only for end codes.
- **Status** (transitions only): `Connecting` before every (re)connect. `Connected` when the PLC
  **answers** (data or end code), not merely when TCP connects, so a PLC that accepts connections
  but never answers shows `Connecting → Disconnected`, not a flapping `Connected`. `Disconnected`
  on a connect failure or a cycle ended by the connection, or `client_error: …` when the factory
  fails. A deliberate stop closes the connection and reports nothing.
- **Shutdown.** `stop()` ends waits at once. A request or connect in progress completes first, so
  `stop()` can take up to one request timeout plus one connect timeout.
- Not done, deliberately: splitting a block after an end code, because end codes are not
  interpreted (same decision as FINS).

## 12. YAML configuration and runtime integration (step 3)

**YAML** (`slmp.devices[]`; reference: `configs/gateway.slmp.example.yaml`; model:
`config::SlmpDeviceConfig` / `config::SlmpPointConfig` in `gateway_config.hpp`). A configuration
may consist of any combination of `opcua`+`assets`, `modbus`, `fins` and `slmp`, with at least one.

| Key | Default | Rule |
| --- | --- | --- |
| `source_id` | required | `[a-z0-9][a-z0-9_-]{0,63}`, unique across Modbus, FINS and SLMP devices, not `opcua-main` |
| `host` | required | non-empty, no whitespace; IPv4 address or host name |
| `port` | **required** | 1..65535; SLMP has no standard port |
| `route.network`, `route.station`, `route.module_io`, `route.multidrop` | `0x00`, `0xFF`, `0x03FF`, `0x00` | decimal or `0x` hex; 0..255 (module I/O 0..65535). Only the range is checked; the PLC validates the routing, and the responses must echo it exactly (§3) |
| `monitoring_timer_ms` | 1000 | multiple of 250, 250..16383750; sent as `ms / 250` (1 s → 4) |
| `poll_interval_ms`, `timeout_ms` | 1000, min(1000, poll) | the Modbus/FINS rules (shared `parse_poll_timing`): 100..3600000, 10..60000, timeout ≤ poll |
| `connect_timeout_ms` | 1000 | 10..60000; independent of the poll interval |
| `max_words_per_read` | 960 | 1..960 |
| `d_area_words` | 8000 | 1..16777216 (D0..D(n−1)); the conservative default D0..D7999, configurable to the PLC's range |
| `max_gap_words` | 0 | 0..959 |
| `retry.max_attempts` | 2 | 1..5 (requests per read that reach the PLC; only listed end codes are repeated) |
| `retry.retry_delay_ms` | 100 | 0..5000 |
| `retry.retryable_end_codes` | `[]` | strings `0x` + four hex digits, nonzero, no duplicates; exact codes |
| `points[]` | at least one | `asset`, `tag` (unique across all sources), `unit`, `d_address` (decimal D number, 0..16777215), `type` (`bool`, `uint16`, `int16`, `uint32`, `int32`, `float32`), `word_order` (required exactly for 32-bit types), `bit` (0..15, required exactly for `bool`), `scale` (finite, nonzero, not for `bool`) |

- Every point must lie in `D0..D(d_area_words−1)`, and a 32-bit point needs
  `max_words_per_read` ≥ 2.
- Errors name the file, line, column and path (`slmp.devices[0].points[2].d_address: ...`) and
  are all reported at once, like every other section.
- The loader's end-code list, `word_order`/`bit`/`scale` rules and poll timing share their code
  with the FINS section (`parse_retryable_end_codes`, `check_word_bit_scale`,
  `parse_poll_timing`). The FINS messages are unchanged.

Deliberately **not** configurable in YAML (module defaults, available through the C++ API):
- the stale-connection reconnect (always on, once per read);
- the cross-cycle backoff (3 failed cycles, 1 s doubling to 60 s, jitter 0.2);
- end-code masks (only exact codes);
- other device types than D.

**Runtime** (`src/runtime/slmp_source_factory.*`): `slmp_source_config_from()` and
`slmp_source_options_from()` map a device onto the configuration-independent SLMP module, so the
module keeps building standalone. The monitoring timer is converted from ms to 250 ms units; a
value the loader would reject maps to 0, which the client rejects. `make_slmp_source()` creates
a `MitsubishiSlmpSource` with `SlmpTcpClient`.

`make_gateway_runtime()` creates one source per device after the OPC UA, Modbus and FINS sources.
The item table lists SLMP sources last, with protocol `slmp_tcp`, target `<host>:<port>`, item
IDs in point order, and locator `<asset>/<tag>`. Building the runtime does not connect; the
source connects on its worker thread after `start()`.

Published points carry `"protocol": "slmp_tcp"` and `"source_timestamp": null`. Failed reads are
not published. They are counted per item in `event=no_value_updates`, with `last_status` set to
the raw end code (for end-code failures only) and the diagnostic. Connection states are logged as
`component=slmp_tcp` (see `docs/RUNBOOK.md`, "Mitsubishi SLMP device not delivering data").
`MitsubishiSlmpSource` validates again when it is built, so anything the loader would reject
surfaces as a `StartupError` (defence in depth).

**Tests** (GoogleTest, in `gateway_tests`; they need yaml-cpp and the runtime, so they are part of
the full build only):
- `SlmpConfig.*` (30 cases, `tests/config/slmp_config_test.cpp`):
  - accepted: documented defaults, default timeout capped by a short poll interval, every
    device and point option, route fields in decimal and hex, monitoring timer bounds,
    24-bit addresses with a configured range, the example file, existing examples without
    SLMP, combination with OPC UA, Modbus and FINS, two devices on one endpoint;
  - rejected: missing/invalid port and host, route ranges and syntax, a monitoring timer that
    is 0, too large or not a multiple of 250, timeout > poll, connect timeout range, limits,
    retry settings, end-code syntax and duplicates, unknown keys, an empty or malformed
    section, reserved, invalid or duplicate source IDs across protocols, duplicate
    (asset, tag), messages naming `slmp`, `d_address` syntax and range, types,
    `word_order`/`bit`/`scale` rules, the default D0..D7999 bound and a configured larger
    range, the per-read limit;
  - all errors reported at once.
- `SlmpSourceFactory.*`, `SlmpItemTable.*`, `SlmpMakeGatewayRuntime.*` (12 cases,
  `tests/runtime/slmp_runtime_test.cpp`):
  - locator and field-by-field mapping, including the monitoring timer conversion;
  - defaults equal the module defaults, and a timer outside the wire unit is rejected at
    build time;
  - retry settings; every loader-accepted device builds a source (the example file and edge
    values); invalid devices are rejected at build time (`StartupError` through
    `make_gateway_runtime()`);
  - item table order and bindings after FINS; an SLMP-only runtime and the example file build
    without network activity.
- `SlmpEndToEnd.*` (3 cases): `GatewayRuntime` with a real `MitsubishiSlmpSource` and
  `SlmpTcpClient` polling the fake PLC over TCP.
  - The published points are checked: asset, tag, unit, scaled and signed values, float32 low
    word first, quality, `slmp_tcp`, no source timestamp, and one connection for all cycles.
  - A block answered with end code `0xC051` publishes nothing and is counted with `last_status`
    `0xC051` and diagnostic `slmp_end_code_0xC051`.
  - A PLC that closes the connection after every response loses no other point.

## 13. PLC simulator and process-level validation (step 4)

**Simulator** (`slmp-simulator/`, see its README). It is a Python ≥ 3.12 package using only the
standard library, with asyncio, in the same layout as `modbus-simulator/`: settings from
environment variables and flags, JSON or text logs, a health check doing a real Device Read, a
Dockerfile, and pytest tests.
- **Protocol.** SLMP 3E binary over TCP, written independently of the C++ codec (from the same
  frame layout, byte by byte). Its tests use the literal §2 fixtures, so the two implementations
  are cross-checked through the documented vectors rather than through shared code.
- **Served command.** Only Device Read `0401`/`0000` of D registers. Unsupported
  commands/subcommands, devices, point counts, ranges, data lengths and routes get end codes with
  standard 9-byte error information. These are the simulator's own choice of codes and are not a
  reference for real PLCs. Unmapped D registers read 0, like a real PLC's.
- **Model.** A deterministic bottle filler: every type and both word orders across D100..D400.
  `configs/gateway.slmp.example.yaml` maps exactly these registers.
- **PLC-like behavior for tests:** a configurable D range (`--d-points`, default 8000), served
  route, idle timeout (closes quiet connections, like a PLC alive check) and response delay.

**Process-level end-to-end tests** (`gateway/tests/integration/slmp_end_to_end_test.cpp`, suite
`SlmpGatewayEndToEnd`, 7 cases):
- **Three independent processes**, each in its own OS process and talking only over loopback:
  the real `gateway` executable, a real Mosquitto broker (`MosquittoProcess`) and the simulator
  (`SlmpSimulatorProcess`, run as `python -m slmp_simulator`; it counts as ready once it answers
  a real Device Read).
- **Observed only from outside**, like in a deployment: MQTT messages through a Paho subscriber
  on the broker, the gateway's log and exit code, and the simulator's log.
- **Harness.** The helpers `GatewayProcess`, `read_file`, `wait_for_log`, `log_contains` and
  `first_number` moved unchanged from `gateway_end_to_end_test.cpp` to
  `integration/gateway_process.hpp`, so both end-to-end suites share them; `count_of` and
  `GatewayProcess::running()` are new.

| Case | Verifies |
| --- | --- |
| `PublishesEveryDRegisterOfThePlcWithSlmpMetadataOverOneConnection` | all 9 topics; every message GOOD, `slmp_tcp`, QoS 1, not retained, `source_timestamp` null, asset/tag/unit, and the exact values of the constants (`-12.5` from int16 × 0.1, `-3500` int32 high word first, `2.5` float32 high word first); domains of the changing values; log events; a clean SIGTERM exit; **one** TCP connection for all polls (counted in the simulator's log) |
| `PublishedValuesFollowTheSimulatedPlcOverTime` | the heartbeat (uint16) and bottle counter (uint32 low word first, above 65535) never go backwards and do advance |
| `EndCodeForARegisterBeyondThePlcRangeIsCountedNotPublished` | a point beyond the PLC's real D range (the simulator with 1000 registers, the gateway told 12288) gets end code `0xC056`: never published, counted in `event=no_value_updates` with `last_status=0x0000C056` and diagnostic `slmp_end_code_0xC056`, no `Disconnected`, while every other point keeps publishing |
| `StartsBeforeThePlcAndRecoversFromAPlcPowerCycle` | the gateway starts before the PLC (`connect_failed`, keeps running), publishes once the PLC is up, survives a SIGKILL of the PLC (power loss, connection reset), and publishes data from the restarted PLC (its heartbeat starts again) in the same gateway process |
| `PlcIdleTimeoutShorterThanThePollIntervalCostsNoData` | the PLC closes connections after 300 ms idle while the gateway polls every 1 s: each poll finds the connection closed, reconnects and repeats the read (≥ 4 idle closes), with no `Disconnected`, no failed read, and every payload valid |
| `HungPlcTimesOutAndTheGatewayRecoversWhenItAnswersAgain` | SIGSTOP of the PLC (TCP up, nothing answered): `Disconnected` with `timeout`, failed reads counted, backoff; after SIGCONT publishing resumes |
| `ConfigurationErrorsStopTheGatewayAtStartupWithExitCode2` | a point outside the configured D range is a configuration error: exit code 2, with the path and reason in the log |

The tests run wherever `IEG_SIMULATOR_PYTHON` and `IEG_MOSQUITTO` are set. This is already the
case in the CI `build-test` and `sanitizers` jobs, where `IEG_REQUIRE_INTEGRATION=1` makes them
fail instead of skip; the SLMP simulator needs nothing beyond the standard library from that
interpreter. A new CI job `slmp-simulator` runs the simulator's pytest suite and builds its
Docker image.

**Validation:**
- The simulator's pytest suite: 49 tests.
- `SlmpGatewayEndToEnd`: 7 cases, also run with ASan+UBSan- and TSan-instrumented gateway
  binaries (CI `sanitizers` job), and stable over repeated and parallel runs.
- Mutations each make an end-to-end test fail:
  - no immediate reconnect after an idle close;
  - word orders swapped in the factory;
  - end codes treated as connection failures;
  - a simulator that echoes another station;
  - a simulator that ignores its idle timeout;
  - a wrong protocol label.

**Not established by any of this:** compatibility with a real MELSEC PLC. The simulator and the
gateway agree with each other and with the documented frame layout; the device-specific points
of §8 remain open until hardware tests.

## 14. Delivery audit (step 5)

### 14.1 Delivered

| Area | Files |
| --- | --- |
| SLMP client, codec, decoders, retry policy, acquisition source | `gateway/include/ieg/slmp/`, `gateway/src/slmp/` (targets `gateway_slmp_protocol`, `gateway_slmp_tcp`, `gateway_slmp_source`; `cmake/SlmpTargets.cmake`) |
| Configuration and runtime | `slmp:` section (`gateway_config.hpp`, `config_loader.cpp`), `src/runtime/slmp_source_factory.*`, item table and factory wiring |
| PLC simulator | `slmp-simulator/` (Python standard library, Dockerfile, README) |
| Demo | `compose.slmp.yaml`, `configs/gateway.slmp.example.yaml` (the demo configuration; the simulator's register map) |
| Scripts | `scripts/slmp/standalone-check.sh`, `scripts/slmp/integration-test.sh` (final integration test), `scripts/compose-slmp-smoke-test.sh`, `scripts/slmp/telemetry_validator.py` |
| Documentation | this document, `slmp-simulator/README.md`, RUNBOOK sections 13 ("Mitsubishi SLMP device not delivering data") and 19, README, CHANGELOG, `docs/references/`, `THIRD_PARTY_NOTICES.md` |

### 14.2 CI integration (`.github/workflows/ci.yml`)

| Job | SLMP coverage | Status |
| --- | --- | --- |
| `build-test` (GCC/Clang × Debug/Release, `-Werror`) | builds every SLMP target; CTest runs the 7 standalone-harness executables, the dependency guard, 45 GoogleTest cases and the 7 process-level `SlmpGatewayEndToEnd` cases (`IEG_REQUIRE_INTEGRATION=1`: not skippable) | existing job, no change needed |
| `sanitizers` (ASan+UBSan, TSan) | the same complete suite under both sanitizers, including the sanitized gateway executable in the SLMP end-to-end tests | existing job, no change needed |
| `clang-tidy`, `format` | every SLMP source, header and test | existing jobs, no change needed |
| `slmp-simulator` | simulator pytest suite (49 tests) and its Docker image build | **new** |
| `slmp-standalone` | `scripts/slmp/standalone-check.sh --sanitizers`: direct `g++ -std=c++20 -Werror` build, standalone CMake project without FetchContent, link check (C/C++ runtime only), ASan+UBSan, TSan | **new** |
| `slmp-integration` | `scripts/slmp/integration-test.sh build`: the final integration test, ending with `PASS: SLMP integration test` | **new** |
| `compose-demo-slmp` | `scripts/compose-slmp-smoke-test.sh`: the Compose demo, ending with `PASS: MVP 5 SLMP Compose demo smoke test` | **new** |

`scripts/ci/check-integration-prereqs.sh` is unchanged. The SLMP end-to-end tests use the same
`IEG_SIMULATOR_PYTHON` and `IEG_MOSQUITTO` as the existing integration tests; the SLMP simulator
needs only the standard library from that interpreter.

### 14.3 Dependency review

- **No external SLMP/MC protocol library.** The client is the repository's own code using only
  the C++ standard library and POSIX sockets. `slmp_dependency_guard` enforces an include
  whitelist on every SLMP file, and the standalone check verifies that the SLMP test executables
  link only `libstdc++`, `libm`, `libgcc_s` and `libc`.
- **Gateway executable and image: no new runtime dependency.** The stripped Release binary built
  from the image's whitelisted Docker context (see §14.4) needs only mbedTLS (crypto, x509),
  libmodbus, SQLite and the C/C++ runtime, the same as before SLMP. `docker/gateway/Dockerfile`
  and `/.dockerignore` need no change.
- **Build graph.** `gateway_runtime` links `gateway_slmp_source` PRIVATE. The SLMP module does not
  depend on the configuration library: `slmp_source_factory` maps the configuration onto it, so
  `standalone/slmp` keeps building without yaml-cpp, spdlog and the rest. The only project
  headers the module uses are the four header-only, std-only ones it shares with FINS.
- **Simulator.** No runtime dependency (`dependencies = []`). Its development dependencies,
  `pytest>=8` and `pytest-asyncio>=0.24`, are unpinned minimum versions, like the Modbus
  simulator's. The base image is `python:3.12-slim`, as for the other simulators.
- **CI and tests.** Added `mosquitto-clients` (Ubuntu package, part of Eclipse Mosquitto) for the
  `slmp-integration` job. The validator and scripts need only Bash and the Python standard
  library.
- `THIRD_PARTY_NOTICES.md` now states that SLMP adds no third-party component and lists the
  Mosquitto clients.

### 14.4 Docker, health checks and configuration

**`slmp-simulator/Dockerfile`:**
- two stages: a venv with `pip install --no-deps .` and `pip check`, then a slim runtime image;
- non-root user uid 10004 (unique next to 10001–10003), and the tests excluded from the context
  (`.dockerignore`);
- `ENV` defaults that match `Settings`, port 5000, and an exec-form `ENTRYPOINT`;
- `HEALTHCHECK` runs `python -m slmp_simulator.healthcheck`, a real Device Read of D0, not a TCP
  connect.

Behavior of the image:
- `pip check` is clean;
- the log is JSON and the server listens on `0.0.0.0:5000`;
- the `HEALTHCHECK` command returns 0 while the simulator serves and 1 after it stopped;
- it reads the same `SLMP_SIM_*` variables as the server, so a non-default route or port stays
  consistent, and a mismatch is reported unhealthy;
- SIGTERM gives exit code 0 with a `stopped` event, which the smoke test relies on;
- an invalid setting exits with code 2.

**`compose.slmp.yaml`:**
- Mosquitto is extended from `compose.yaml`; the gateway service is defined in full, because the
  MVP 1 gateway depends on `plant-simulator`, which this stack does not run.
- The gateway waits for `slmp-simulator` and `mosquitto` to be healthy, has a 15 s stop grace
  period and `IEG_LOG_LEVEL=info`, and mounts `configs/gateway.slmp.example.yaml`.
- Host ports are bound to 127.0.0.1 only.

The demo configuration targets `slmp-simulator:5000` and `mosquitto:1883`, matching the image's
port and the broker. The CI job `compose-demo-slmp` runs the stack
(`scripts/compose-slmp-smoke-test.sh`).

### 14.5 Test inventory

| Level | Where | Count | Runs in |
| --- | --- | --- | --- |
| Codec, TCP client, decoders, retry policy, read planning, source | `gateway/tests/slmp/*` (local harness) | 89 cases in 6 executables, plus the dependency guard | CTest (`build-test`, `sanitizers`), `slmp-standalone` |
| Configuration | `gateway/tests/config/slmp_config_test.cpp` | 30 | CTest |
| Factory, item table, `make_gateway_runtime()`, in-process runtime end to end | `gateway/tests/runtime/slmp_runtime_test.cpp` | 12 + 3 | CTest |
| Process-level end to end (gateway + Mosquitto + simulator) | `gateway/tests/integration/slmp_end_to_end_test.cpp` | 7 | CTest (not skippable in CI) |
| Simulator | `slmp-simulator/tests/` | 49 | `slmp-simulator`, `slmp-integration` |
| Final integration script | `scripts/slmp/integration-test.sh` | 15 checks in 4 stages | `slmp-integration` |
| Compose smoke test | `scripts/compose-slmp-smoke-test.sh` | 5 stages | `compose-demo-slmp` |

### 14.6 Missing tests and known gaps

Not tested, and what would close the gap:

1. **No real Mitsubishi PLC.** Every result above is against the repository's own simulator,
   whose codec was written independently but from the same documentation. This needs a test on
   authorized equipment: an iQ-F (FX5) or Q/iQ-R CPU with its Ethernet port configured for an
   SLMP/MC protocol TCP connection in binary code. It should confirm the open points of §8:
   - the strict routing echo, especially for routed requests;
   - the D range and the 960-word reads;
   - the end codes for out-of-range reads;
   - idle/alive-check behavior and connection limits;
   - the word order of the plant's 32-bit values.
2. **Routed requests** (network ≠ 0, other stations, multi-CPU module I/O) are tested only
   against the simulator's strict echo; relays through real networks are untested.
3. **Variants out of scope:** 4E frames, ASCII code, UDP, devices other than D (W, R, ZR, M, ...),
   bit-unit reads, random/block reads (0403/0406), and writes (by design).
4. **Multiple gateways or connections to one PLC**, and PLC connection limits (the gateway is
   tested with one connection per device).
5. **Long-running behavior.** There is no soak test: hours of polling, memory stability, or
   counter wrap of `bottle_count` beyond 2^32 or of `heartbeat` at 65535. The tests run seconds
   to minutes.
6. **Performance.** No measurement of poll latency or throughput for large point sets
   (many 960-word blocks) or many SLMP devices in one gateway.
7. **Network faults between hosts** (packet loss, half-open connections after a switch or cable
   failure, middlebox RSTs). Covered only through loopback equivalents: SIGKILL, SIGSTOP, idle
   close and timeouts.
8. **Two mutants survive** (§7), by design.

### 14.7 Acceptance checklist

| Criterion | Verified by |
| --- | --- |
| SLMP 3E binary Device Read of D words over TCP, no external SLMP library | codec/client tests, dependency guard, standalone link check |
| Decoding of bool/uint16/int16/uint32/int32/float32, word order, scale | decoder tests, end-to-end value checks |
| Acquisition through `IAcquisitionSource`, reconnection under the source's control | source tests, `SlmpGatewayEndToEnd` (power cycle, idle timeout, hung PLC) |
| YAML `slmp:` section with the agreed defaults (port required, D0..D7999, 960 words, 1 s timer, strict routing) | configuration tests |
| MQTT telemetry via the existing pipeline (`slmp_tcp`) | runtime and end-to-end tests, integration script, Compose smoke test |
| PLC simulator, process-level validation with the real gateway and Mosquitto | `SlmpGatewayEndToEnd`, `scripts/slmp/integration-test.sh` |
| CI integration | §14.2 |
| Documentation of behavior, operation and gaps | §14.1, §14.6, RUNBOOK 13/19 |
| Real PLC compatibility | **open** (§14.6 item 1) |
