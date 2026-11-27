#!/usr/bin/env bash
# Runs the standard store-and-forward benchmark set (docs/MVP3_PERFORMANCE.md) and writes
# <out>/env.txt and <out>/results.jsonl; bench/report.py turns them into tables.
#
#   bench/run-store-bench.sh <ieg-store-bench> <store-dir> <out-dir> [repeats]
#
# Build the benchmark in Release:
#   cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DGATEWAY_BUILD_BENCHMARKS=ON \
#         -DGATEWAY_BUILD_TESTS=OFF
#   cmake --build build-bench --target ieg-store-bench
#
# <store-dir> must be on the storage being characterized (not tmpfs: fsync would be free).
# The MQTT scenario starts its own Mosquitto (IEG_MOSQUITTO, default /usr/sbin/mosquitto) on a
# free loopback port. Takes about 30 minutes with 3 repeats.
set -euo pipefail

bench="$(realpath "${1:?usage: run-store-bench.sh <ieg-store-bench> <store-dir> <out-dir> [repeats]}")"
dir="$(realpath -m "${2:?store dir}")"
out="$(realpath -m "${3:?out dir}")"
repeats="${4:-3}"
mosquitto="${IEG_MOSQUITTO:-/usr/sbin/mosquitto}"
mkdir -p "$dir" "$out"
results="$out/results.jsonl"
: >"$results"

broker_pid=""
cleanup() {
    [[ -n "$broker_pid" ]] && kill "$broker_pid" 2>/dev/null && wait "$broker_pid" 2>/dev/null
    rm -f "$dir"/*.db "$dir"/*.db-wal "$dir"/*.db-shm "$out/mosquitto.conf"
}
trap cleanup EXIT

{
    echo "date: $(date -u +%FT%TZ)"
    echo "git: $(git -C "$(dirname "$0")" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "kernel: $(uname -sr)"
    lscpu | grep -E '^(Model name|CPU\(s\)|Thread\(s\) per core|L3 cache)'
    free -h | head -2
    echo "store filesystem:"
    df -hT "$dir" | tail -1
    findmnt -no SOURCE,FSTYPE,OPTIONS --target "$dir" || true
    lsblk -o NAME,SIZE,ROTA,MODEL 2>/dev/null || true
    echo "sqlite (runtime library): $(sqlite3 --version 2>/dev/null || dpkg-query -W -f '${Version}' libsqlite3-0)"
    echo "benchmark binary: $bench"
    strings -a "$bench" | grep -m1 -E '^GCC: |clang version' || true
    echo "mosquitto: $("$mosquitto" -h 2>&1 | head -1)"
    echo "repeats: $repeats"
} >"$out/env.txt"

run() { # scenario args...: one measured run appended to results.jsonl
    "$bench" "$@" "dir=$dir" >>"$results"
}
warmup() { # same as run, result discarded
    "$bench" "$@" "dir=$dir" >/dev/null
}

echo "==> storage floor: fdatasync of 4 KiB"
for _ in $(seq "$repeats"); do run fsync count=500; done

echo "==> encode (topic + JSON per live point)"
warmup encode count=50000
for _ in $(seq "$repeats"); do run encode count=200000; done

echo "==> target rates 100/500/1000 msg/s, 15 s each"
for sync in full normal; do
    for mode in batch single; do
        warmup rate rate=500 seconds=3 mode="$mode" sync="$sync"
        for rate in 100 500 1000; do
            for _ in $(seq "$repeats"); do
                run rate rate="$rate" seconds=15 mode="$mode" sync="$sync"
            done
        done
    done
done

echo "==> maximum throughput by batch size"
for sync in full normal; do
    warmup max batch=100 messages=5000 sync="$sync"
    for batch in 1 10 100 500 1000; do
        messages=20000
        [[ "$batch" == 1 && "$sync" == full ]] && messages=1000 # about 5 ms per commit here
        for _ in $(seq "$repeats"); do
            run max batch="$batch" messages="$messages" sync="$sync"
        done
    done
done

echo "==> replay (peek 100 + acknowledge) from a backlog"
for sync in full normal; do
    warmup replay backlog=5000 sync="$sync"
    for backlog in 1000 10000 100000; do
        for _ in $(seq "$repeats"); do run replay backlog="$backlog" sync="$sync"; done
    done
done

echo "==> physical size through the store life cycle (default limits: 100000 messages, 64 MiB)"
for payload in 204 1024; do
    for overflow in drop_oldest reject_new; do
        run physical payload="$payload" overflow="$overflow" max_messages=100000 \
            max_bytes=67108864
    done
done

echo "==> storage that cannot grow (RLIMIT_FSIZE)"
for backlog in 2000 20000; do run fulldisk backlog="$backlog"; done

echo "==> MQTT alone (QoS 1, one PUBACK at a time), local Mosquitto"
port="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')"
printf 'listener %s 127.0.0.1\nallow_anonymous true\npersistence false\nlog_dest none\n' \
    "$port" >"$out/mosquitto.conf"
"$mosquitto" -c "$out/mosquitto.conf" &
broker_pid=$!
python3 - "$port" <<'PY' # wait until the broker accepts connections (at most 10 s)
import socket, sys, time
deadline = time.monotonic() + 10
while time.monotonic() < deadline:
    try:
        socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=0.2).close()
        sys.exit(0)
    except OSError:
        time.sleep(0.05)
sys.exit("mosquitto did not open its port")
PY
warmup mqtt port="$port" messages=2000
for _ in $(seq "$repeats"); do run mqtt port="$port" messages=20000; done

echo "==> done: $results"
