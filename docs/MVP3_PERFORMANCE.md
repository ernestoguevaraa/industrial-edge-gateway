# MVP 3 — Store-and-forward performance and capacity

Measurements of the SQLite store-and-forward path (`SqliteMessageStore`, `StoreForwardConsumer`,
`MqttPublisher`) to decide whether MVP 3 is ready for v0.3.0. Audit 3.5, commit `0c8ff17`
(gateway code unchanged by this audit). The benchmarks use the real store and the real
publisher, never mocks, and are not part of CTest or of the mandatory CI jobs.

**Summary.** Every figure below was measured on one development laptop (§1) and is an
observation of that host, **not a guarantee or specification of the product**; repeat the
benchmarks (§2) on the target hardware before sizing a deployment. On this host SQLite is not the
bottleneck at any rate the gateway acquires: with the consumer's batching it sustained 20 000
messages/s for 30 s (20 times the 1 000/s target) with 10 % of one core and `sync: full`. The
end-to-end replay is bounded by QoS 1 publishing with one PUBACK at a time (about 0.1 ms per
message on loopback) plus, with `sync: full`, one fsync per acknowledged batch of 100: about
6 100 messages/s for short replays and about 3 000/s sustained on this host. The physical store
was observed at up to about 1.36 times `max_bytes` plus a 4 MiB write-ahead log; it never shrinks
and reuses its free pages. A full disk blocks the replay, because deleting also needs disk space;
the stored backlog is kept and the store recovers as soon as space is available, but new
telemetry acquired meanwhile is not stored (§7a). No reproducible defect or severe degradation of
the gateway was found; the implementation and its defaults are unchanged.

## 1. Conditions

| Item | Value |
|---|---|
| CPU | 12th Gen Intel Core i7-1260P (laptop, 8 logical CPUs visible), 18 MiB L3 |
| RAM | 11 GiB |
| OS | Ubuntu 24.04 on WSL 2, kernel 6.6.87.2-microsoft-standard-WSL2 |
| Storage | ext4 (`rw,relatime,discard,data=ordered`) on a 1 TB virtual disk (Hyper-V VHDX on the Windows host); not tmpfs |
| SQLite | 3.45.1 (system `libsqlite3`), store defaults: WAL, `locking_mode=EXCLUSIVE`, page 4096, auto-checkpoint 1000 pages |
| Compiler | GCC 13.3.0, Release (`-O3`), `-Werror` |
| Broker | Mosquitto 2.0.18 on loopback, `persistence false` |
| Messages | topic 43 bytes, compact JSON payload 204 bytes (median of real telemetry from the MVP 3 smoke test: 246 bytes per message); 1 KiB payloads for the byte-limit case |
| Consumer defaults | `spill_batch` 500, `spill_interval` 1 s, `replay_batch` 100, `max_attempts` 10 |
| Repetitions | 3 per configuration after a discarded warm-up run; tables show the median over the runs and (min-max) where the runs differ |
| Percentiles | nearest-rank (lower) over the samples of one run; `n` is the number of samples per run. With fewer than 100 samples p95 and p99 are order statistics next to the maximum (for n = 15 both are the second-largest value) and must not be read as stable tail estimates |

Two properties of this host dominate some numbers and must be considered before applying them to
the target hardware:

- **fsync is slow.** `fdatasync` of 4 KiB costs 5.2 ms (p50), 6.8 ms (p95), 7.8 ms (p99) through
  the virtual disk. Every `sync: full` commit pays about one such flush. An industrial SSD or
  eMMC is usually faster; SD cards can be slower.
- **The CPU throttles under sustained load.** A pure single-thread CPU loop (SHA-256, no I/O)
  drops from 2.06 M/s in its first 5 s to 1.37 M/s after about 4 s of load (factor 0.66). Runs
  longer than a few seconds therefore measure the throttled CPU; this is why the 100 000-message
  replays below are about half as fast per message as the 10 000-message ones. The per-chunk
  profile of a long MQTT run (11 400/s, then a flat 4 300-5 600/s) shows a plateau, not a
  continuing decline, and the gateway's RSS stays flat, so no cost grows with the backlog.

## 2. How to reproduce

```bash
# Benchmark executable (not built by default)
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DGATEWAY_BUILD_BENCHMARKS=ON \
      -DGATEWAY_BUILD_TESTS=OFF
cmake --build build-bench --target ieg-store-bench gateway

# Store, MQTT-alone and storage scenarios (about 15 minutes with 3 repeats)
bench/run-store-bench.sh build-bench/gateway/ieg-store-bench ~/ieg-bench/store ~/ieg-bench/out 3

# End-to-end replay with the gateway executable, Mosquitto and the OPC UA simulator
IEG_SIMULATOR_PYTHON=~/ieg-dev/simvenv/bin/python \
  bench/e2e-replay.sh build-bench/gateway/gateway build-bench/gateway/ieg-store-bench \
                      ~/ieg-bench/store ~/ieg-bench/out "1000 10000 100000" 3
IEG_BENCH_SYNC=normal IEG_SIMULATOR_PYTHON=... bench/e2e-replay.sh ...   # same with sync: normal

python3 bench/report.py ~/ieg-bench/out    # Markdown tables (median and range)
```

The store directory must be on the storage being characterized. `env.txt` in the output
directory records the host, filesystem, SQLite version and compiler of the run. Single
scenarios can be run directly, e.g. `ieg-store-bench rate rate=1000 seconds=15 mode=batch
sync=full dir=...`; see the comment of each scenario in `gateway/bench/store_bench.cpp`.

Measurement hygiene: payloads are generated before the clock starts, latencies go to
preallocated vectors, nothing is logged inside a measured loop (the only log lines are the MQTT
publisher's connect/stop, outside it), each run uses a fresh store file, and the e2e receiver
keeps the received messages in memory and writes them only after the run.

## 3. Store: target rates

`mode=batch` is what the consumer does while it stores (`StoreForwardConsumer::spill`: one
`enqueue_batch` when 500 messages are pending or the oldest has waited 1 s). `mode=single` is one
`enqueue()` per message, for comparison only (the gateway never stores that way). "Persist" is
the time from a message's arrival to its commit, so it includes the batching wait.

| sync | mode | target/s | achieved/s | commits/s | n commits | commit p50 / p95 / p99 ms | n messages | persist p50 / p99 ms | CPU % of one core |
|---|---|---|---|---|---|---|---|---|---|
| full | batch | 100 | 100.0 | 1.0 | 15 | 11.4 / (19.5) / (19.5) | 1 500 | 509 / 1 009 | 0.4 |
| full | batch | 500 | 499.8 | 1.0 | 15 | 11.8 / (21.0) / (21.0) | 7 500 | 514 / 1 004 | 2.0 |
| full | batch | 1 000 | 999.0 | 2.0 | 30 | 12.2 / (20.3) / (20.5) | 15 000 | 265 / 511 | 3.4 |
| full | batch | 20 000 (30 s, 1 run) | 19 998 | 40.0 | 1 200 | 3.4 / 6.4 / 21.7 | 600 000 | 16.7 / 42.7 | 10.4 |
| normal | batch | 100 | 100.1 | 1.0 | 15 | 0.46 / (0.60) / (0.60) | 1 500 | 491 / 991 | 0.4 |
| normal | batch | 500 | 500.0 | 1.0 | 15 | 1.26 / (1.53) / (1.53) | 7 500 | 501 / 991 | 1.6 |
| normal | batch | 1 000 | 1 000.0 | 2.0 | 30 | 1.14 / (1.53) / (14.2) | 15 000 | 252 / 497 | 2.8 |
| normal | batch | 20 000 (30 s, 1 run) | 20 000 | 40.0 | 1 200 | 0.55 / 3.2 / 25.6 | 600 000 | 13.7 / 40.9 | 9.8 |
| full | single | 100 | 100.0 | 100.0 | 1 500 | 3.45 / 7.50 / 8.16 | 1 500 | 3.7 / 87.6 | 2.8 |
| full | single | 500 | **346** (342-354) | 346 | about 5 200 | 2.66 / 5.00 / 6.18 | about 5 200 | **4 032 / 6 628** | 4.6 |
| full | single | 1 000 | **250** (221-361) | 250 | about 3 700 | 4.15 / 4.99 / 6.14 | about 3 700 | **19 441 / 44 520** | 4.1 |
| normal | single | 1 000 | 999.3 | 999.3 | 15 000 | 0.06 / 0.07 / 0.10 | 15 000 | 0.3 / 13.7 | 8.1 |

Values in parentheses come from fewer than 100 samples (n commits): they are the second- or
third-largest commit of the run, not a tail estimate. The persist latencies of `mode=batch` are per message,
but messages of one batch share the batch's commit, so they are not independent samples; their
distribution is shaped by the spill interval (uniform waiting time of up to 1 s). Ranges over the
3 runs are narrow (for example commit p50 at 1 000/s full: 10.4-17.9 ms; achieved rates within
0.1 %); the full tables with ranges come from `bench/report.py`. The two 20 000/s rows are single
30-second runs.

- With the consumer's batching every target rate is met with large margin, in both sync modes.
  The 500-1 000 ms persist latency is the spill interval (design D6), not storage cost: while
  storing, a crash loses at most that window (documented in the design, §7.4).
- One commit per message with `sync: full` cannot exceed about 230 commits/s on this disk (one
  flush each), so `mode=single` falls behind at 500 and 1 000/s. This is why the store's
  `enqueue_batch()` exists; `enqueue()` is not used on the hot path.

## 4. Store: maximum throughput and batch size

Closed loop, as fast as possible, 20 000 messages per run (1 000 for batch 1 with `sync: full`).
These are short runs (under 1 s for most), i.e. burst capacity on an unthrottled CPU; the 30 s
run at 20 000/s above is the sustained check.

| sync | batch | n commits | messages/s | commits/s | commit p50 / p99 ms |
|---|---|---|---|---|---|
| full | 1 | 1 000 | 231 | 231 | 3.33 / 7.74 |
| full | 10 | 2 000 | 2 942 | 294 | 3.04 / 7.11 |
| full | 100 | 200 | 23 478 | 235 | 3.46 / 7.19 |
| full | 500 | 40 | 94 190 (83 014-98 758) | 188 | 5.89 / (9.06) |
| full | 1 000 | 20 | 166 165 | 166 | 5.94 / (6.84) |
| normal | 1 | 20 000 | 33 718 | 33 718 | 0.01 / 0.02 |
| normal | 10 | 2 000 | 160 766 | 16 077 | 0.01 / 0.05 |
| normal | 100 | 200 | 425 709 | 4 257 | 0.08 / 2.49 |
| normal | 500 | 40 | 611 945 | 1 224 | 0.39 / (2.64) |
| normal | 1 000 | 20 | 586 452 | 586 | 0.77 / (3.13) |

Values in parentheses: fewer than 100 commits per run (the second-largest value of the run).

- With `sync: full` the cost is the flush: about 230 commits/s regardless of size up to 100
  messages, so throughput grows linearly with the batch; from 500 messages the commit itself
  (about 6 ms) starts to grow. `sync: normal` removes the per-commit flush (WAL synced only at
  checkpoints) and is 2-150 times faster, CPU-bound around 600 000 messages/s.
- The consumer's `spill_batch` of 500 is already past the knee; a larger batch gains little and
  would lengthen the time pending points spend in memory.

## 5. Replay and acknowledge from a backlog (store only)

Backlog written beforehand; the store is reopened (the open includes the integrity check), then
drained as the consumer replays: `peek(100)` and `acknowledge(ids)` until empty, without MQTT.

| sync | backlog | n acknowledges | open ms | messages/s | drain s | peek p50 ms | ack p50 / p99 ms |
|---|---|---|---|---|---|---|---|
| full | 1 000 | 10 | 0.9 | 15 505 | 0.06 | 0.059 | 5.89 / (6.29) |
| full | 10 000 | 100 | 2.8 | 17 701 | 0.56 | 0.073 | 5.88 / 10.6 |
| full | 100 000 | 1 000 | 25.1 | 28 330 | 3.53 | 0.060 | 3.14 / 9.20 |
| normal | 1 000 | 10 | 0.8 | 118 634 | 0.01 | 0.029 | 0.29 / (0.41) |
| normal | 10 000 | 100 | 3.1 | 228 973 | 0.04 | 0.024 | 0.21 / 5.27 |
| normal | 100 000 | 1 000 | 25.1 | 262 144 | 0.38 | 0.023 | 0.20 / 8.78 |

Values in parentheses: 10 samples per run (the second-largest value of the run).

The peek is negligible (60 µs for 100 messages); with `sync: full` each acknowledge of 100 costs
about one flush. Opening a store with 100 000 messages takes 25 ms, dominated by
`PRAGMA quick_check`. (The faster acknowledges at 100 000 with `sync: full` were reproducible in
all three runs; the cause, presumably checkpoint timing in the larger WAL, was not investigated
further because the acknowledge is not the end-to-end bottleneck, §7.)

## 6. Physical size versus the logical limits

One store through its life cycle with the default limits (`max_messages` 100 000, `max_bytes`
64 MiB), batches of 500, `sync: full`. "Logical" is what the limits count (topic + payload
bytes). Sizes in MiB; `-shm` is always 0 (exclusive locking keeps the WAL index in memory).

**246-byte messages** (the message limit is reached first, at 23 MiB logical):

| phase | messages | logical | db | wal | total on disk |
|---|---|---|---|---|---|
| empty | 0 | 0 | 0.00 | 0.01 | 0.02 |
| half | 50 000 | 11.5 | 10.6 | 4.05 | 14.6 |
| limit | 100 000 | 23.1 | 24.7 | 4.06 | 28.8 |
| another 100 000 written (drop_oldest evicts 100 000) | 100 000 | 23.2 | 26.1 | 4.06 | **30.2** |
| drained (replayed) | 0 | 0 | 26.1 | 4.06 | 30.2 |
| refilled to the limit | 100 000 | 23.1 | 26.1 | 4.06 | 30.2 |
| drained again, then half | 50 000 | 11.5 | 26.1 | 4.06 | 30.2 |
| closed cleanly | 50 000 | 11.5 | 26.1 | 0 (removed) | 26.1 (3 344 of 6 689 pages free) |
| reopened (0.01 s) | 50 000 | 11.5 | 26.1 | 0 | 26.1 |

**1-KiB payloads** (the byte limit is reached first, at 62 895 messages): db 82.1 MiB + WAL 4.1
MiB = 86.2 MiB at the limit, 86.8-86.9 MiB at most afterwards, i.e. **1.36 × `max_bytes`**.
`reject_new` behaves the same physically (it refuses instead of evicting; the file reaches the
same size). Both policies kept the store at its limits while one more limit's worth was written:
`drop_oldest` evicted 100 000 (246-byte case) and 62 570 (1-KiB case, logical bytes at exactly
64.00 MiB) messages, `reject_new` rejected the same numbers.

- The database file never shrinks (no `VACUUM`, as designed); deleted messages leave free pages
  that later writes reuse: refilling to the limit after a full replay did not grow the file.
- The write-ahead log grows to about 4 MiB (the 1 000-page auto-checkpoint) and stays at that
  size while the store is open (it is not truncated); a clean close checkpoints and removes it.
- Observed footprint, as a starting point for sizing (an estimate from these runs, not a bound
  the store enforces or guarantees): about **1.4 × `max_bytes` + 8 MiB**, or, when
  `max_messages` is the binding limit, about **300 bytes × `max_messages` + 8 MiB** for messages
  like the demo's. The store limits only the logical bytes; SQLite's B-tree and per-row overhead
  come on top and depend on the message sizes, the page size and the history of deletions, and
  a single large transaction can grow the WAL beyond 4 MiB. Measure with the target's own
  messages (`ieg-store-bench physical payload=<bytes>`) and keep a margin.

## 7. Replay end to end

The gateway executable replays a backlog written beforehand (topics `bench/...`, sequence number
in the payload) through Mosquitto to a receiver that timestamps every arrival, while the OPC UA
simulator keeps producing live telemetry (`industrial/...`, about 3 messages/s). "first" and
"empty" are measured from the gateway's start; "live during" is the arrival latency (arrival -
`edge_timestamp`) of live points acquired while the backlog was replayed.

| sync | backlog | runs | missing | duplicates | FIFO | first s | empty s | replay msg/s | live during p50 / max ms | live after p50 ms | gateway CPU % | broker CPU % | gateway RSS MiB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| full | 1 000 | 3 | 0 | 0 | yes | 0.21 | 0.39 | 5 888 | - | 2.3 | 47 | 22 | 10.2 |
| full | 10 000 | 3 | 0 | 0 | yes | 0.21 | 1.84 | 6 126 (5 841-6 286) | 832 / 833 | 2.0 | 59 | 27 | 12.1 |
| full | 100 000 | 3 | 0 | 0 | yes | 0.23 | 31.4 (28.0-32.5) | 3 214 (3 100-3 599) | 15 229 / 30 314 | 2.0 | 69 | 33 | 12.2 |
| normal | 1 000 | 3 | 0 | 0 | yes | 0.21 | 0.33 | 8 476 | - | 2.6 | 80 | 30 | 10.2 |
| normal | 10 000 | 3 | 0 | 0 | yes | 0.21 | 1.38 | 8 580 (8 410-8 897) | 363 / 363 | 2.0 | 79 | 37 | 12.1 |
| normal | 100 000 | 3 | 0 | 0 | yes | 0.23 | 34.9 (27.9-37.8) | 2 886 (2 665-3 620) | 17 871 / 33 852 | 2.1 | 76 | 37 | 12.1 |

In all 18 runs every stored message arrived exactly once, in store order. The replay starts
0.2 s after the gateway starts (process start, configuration, store open, MQTT connect). Memory
does not depend on the backlog (the consumer holds one replay batch of 100). Live telemetry
acquired during the replay waits behind the backlog (strict FIFO, design D16), so its latency is
the remaining drain time; after the backlog it is 2 ms.

### Where the replay time goes

| Component | Evidence | Cost per replayed message |
|---|---|---|
| MQTT QoS 1, one PUBACK at a time | `MqttPublisher` alone: 9 642/s (9 210-9 726), PUBACK p50 0.096 ms, p99 0.21 ms, 88 % of one core | about 0.10 ms |
| Store acknowledge, `sync: full` | §5: 5.9 ms per acknowledge of 100 | about 0.06 ms |
| Store acknowledge, `sync: normal` | §5: 0.2 ms per 100 | about 0.002 ms |
| Store peek | §5: 0.06 ms per 100 | under 0.001 ms |
| JSON | none during replay (stored messages are pre-encoded, ADR-004); live points: `encode()` 1 980 ns per point (505 000/s) | 0 |
| Simulator | supplies the live points only (about 3/s) | 0 |

The model predicts 0.16 ms per message with `sync: full` (about 6 200/s) and 0.10 ms with
`sync: normal` (about 9 600/s); the measured short replays give 0.163 and 0.117 ms (6 126 and
8 580/s). So about two thirds of the replay time is MQTT round trips and, with `sync: full`, one
third the acknowledge flush. Sustained runs (100 000 messages, about 30 s) run on the throttled
CPU (§1) and reach about 3 000/s in both modes: the publish path is CPU-bound (the MQTT-alone
benchmark also falls from 11 000/s to a flat 4 300-5 600/s after its first 10 000-20 000
messages), so the flush saving of `sync: normal` disappears in the noise there. A long replay
therefore drained at roughly 3 000-6 000 messages/s on this host (a full default backlog of
100 000 messages in 20-35 s). These are observations of this laptop and loopback MQTT, not
product figures: a remote broker adds its round-trip time to every message (at 5 ms RTT the
replay is bounded by about 200 messages/s), and other storage changes the flush cost.

## 7a. Storage that cannot grow

`RLIMIT_FSIZE` limits every file of the process to its current size (a full disk as seen by
SQLite: `SQLITE_IOERR_WRITE`; `ENOSPC` would give `SQLITE_FULL`, handled identically).

| step | backlog 2 000 (WAL never checkpointed) | backlog 20 000 (WAL after a checkpoint) |
|---|---|---|
| writes until the limit | fail at once | 13 more batches of 500 fit into the existing WAL and free pages, then fail |
| peek | ok | ok |
| acknowledge 100 | **fails** | ok (fits into the WAL) |
| drain 5 000 more | **fails** | **fails** |
| write 500 after the drain attempt | fails | fails |
| write 500 with space restored | ok | ok |

Two kinds of data must be distinguished while the disk is full:

- **The stored backlog** stays intact and readable but cannot be drained: deleting also writes
  (WAL frames), and a checkpoint cannot complete when the database file cannot grow, so the WAL
  keeps growing (observed 4 to 11 MiB with a 50 000-message backlog in an exploratory
run of the same scenario, `ieg-store-bench fulldisk backlog=50000`). Delivered but
  unacknowledged ids are kept in memory so nothing is replayed twice; nothing of the backlog is
  lost, and it is replayed once space is free (the store recovers by itself, design D11).
- **New telemetry** acquired meanwhile is not stored. The gateway stays in MemoryOnly (MVP 2
  semantics): while the broker is reachable, each live point gets one publish attempt and is lost
  if that attempt fails retryably (`memory_only_dropped`); while the broker is also unreachable,
  points wait in the bounded memory queue and the oldest are dropped when it is full
  (`queue_dropped`), and everything still in memory is lost if the process stops or crashes
  (`shutdown_dropped` on a clean stop). Keep free space for at least the WAL (about 4 MiB) on the store's filesystem;
other writers on that filesystem are the real risk, since the store itself stays within its
limits.

## 8. Findings

| # | Finding | Kind | Action |
|---|---|---|---|
| 1 | SQLite sustains 20 000 msg/s with `sync: full` and 10 % CPU using the consumer's batching; target rates (100-1 000/s) use under 4 % CPU | capacity | none |
| 2 | One commit per message with `sync: full` is limited to about 230/s by the flush | known design trade-off (D6) | none: the consumer batches |
| 3 | Points wait up to `spill_interval` (1 s) in memory before they are durable while storing | design (D6, §7.4) | none |
| 4 | End-to-end replay is bound by one-at-a-time QoS 1 publishing (about 0.1 ms per message) plus one flush per 100 acknowledges with `sync: full` | design (D5, D16) | none; more parallelism would be a new feature (several messages in flight changes the ordering and duplicate guarantees) |
| 5 | Live data waits behind the backlog: up to 30 s for a full default backlog on this host | design (D16) | documented |
| 6 | Physical size about 1.36 × `max_bytes` + 4 MiB WAL; file never shrinks; free pages reused | capacity | documented, RUNBOOK sizing |
| 7 | A full disk blocks the drain until space is freed | SQLite physics | documented; no reserve file or VACUUM without a demonstrated need |
| 8 | Replays of 100 000 messages are about half as fast per message as 10 000 | host CPU throttling, not the gateway (pure CPU loop drops to 0.66; RSS flat; per-chunk profile flat) | none |

No defect and no severe degradation of the gateway was reproduced, so no regression test and no
code change; the defaults (`sync: full`, batch sizes, limits) are unchanged.
