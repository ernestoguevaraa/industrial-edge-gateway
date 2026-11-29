#!/usr/bin/env bash
# End-to-end replay benchmark (docs/MVP3_PERFORMANCE.md): the real gateway executable replays a
# backlog written beforehand into its real SQLite store, through a real Mosquitto, while the
# OPC UA plant simulator keeps producing live telemetry. Appends one JSON line per run to
# <out>/e2e.jsonl.
#
#   bench/e2e-replay.sh <gateway> <ieg-store-bench> <store-dir> <out-dir> [backlogs] [repeats]
#
#   backlogs  space-separated backlog sizes (default "1000 10000 100000")
#
# IEG_BENCH_SYNC=normal runs the gateway with persistence.sync: normal (default: full, as in
# configs/gateway.persistence.example.yaml), to separate the cost of the store's fsync from MQTT.
#
# Requires IEG_SIMULATOR_PYTHON (a Python with simulator/requirements.txt) and Mosquitto
# (IEG_MOSQUITTO, default /usr/sbin/mosquitto). Every process runs on this host on free loopback
# ports; the receiver (ieg-store-bench subscribe) timestamps each message on arrival.
#
# Measured per run: time from the gateway start to the first and to the last replayed message,
# replay rate, FIFO order, missing and duplicate messages, the latency (arrival - edge_timestamp)
# of live telemetry acquired while the backlog was being replayed and after it, and CPU and RSS
# of the gateway and of Mosquitto sampled from /proc every 100 ms.
set -euo pipefail

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
gateway="$(realpath "${1:?usage: e2e-replay.sh <gateway> <ieg-store-bench> <store-dir> <out-dir> [backlogs] [repeats]}")"
bench="$(realpath "${2:?ieg-store-bench}")"
dir="$(realpath -m "${3:?store dir}")"
out="$(realpath -m "${4:?out dir}")"
backlogs="${5:-1000 10000 100000}"
repeats="${6:-3}"
python="${IEG_SIMULATOR_PYTHON:?IEG_SIMULATOR_PYTHON is required}"
mosquitto="${IEG_MOSQUITTO:-/usr/sbin/mosquitto}"
sync="${IEG_BENCH_SYNC:-full}"
mkdir -p "$dir" "$out"
work="$(mktemp -d)"
pids=()

cleanup() {
    local pid
    for pid in "${pids[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    for pid in "${pids[@]}"; do
        wait "$pid" 2>/dev/null || true
    done
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

free_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

wait_port() { # port seconds
    python3 - "$1" "$2" <<'PY'
import socket, sys, time
deadline = time.monotonic() + float(sys.argv[2])
while time.monotonic() < deadline:
    try:
        socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=0.2).close()
        sys.exit(0)
    except OSError:
        time.sleep(0.05)
sys.exit(f"port {sys.argv[1]} did not open")
PY
}

# Samples utime+stime (clock ticks) and VmRSS of the given pids every 100 ms until stopped.
readonly SAMPLER='
import os, sys, time
pids = sys.argv[1:]
tick = os.sysconf("SC_CLK_TCK")
out = sys.stdout
while True:
    now = time.time_ns()
    for pid in pids:
        try:
            fields = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
            rss = next(l.split()[1] for l in open(f"/proc/{pid}/status") if l.startswith("VmRSS:"))
        except (OSError, StopIteration):
            continue
        out.write(f"{now} {pid} {(int(fields[11]) + int(fields[12])) / tick} {rss}\n")
    out.flush()
    time.sleep(0.1)
'

readonly ANALYZE='
import json, statistics, sys
from datetime import datetime, timezone
received, samples, start_ns, backlog, gateway_pid, broker_pid, sync = sys.argv[1:8]
start_ns, backlog = int(start_ns), int(backlog)
def unix_ns(stamp):
    return int(datetime.strptime(stamp, "%Y-%m-%dT%H:%M:%S.%fZ")
               .replace(tzinfo=timezone.utc).timestamp() * 1000) * 1_000_000
replayed, live = [], []
for line in open(received):
    recv, topic, payload = line.rstrip("\n").split(" ", 2)
    data = json.loads(payload)
    if topic.startswith("bench/"):
        replayed.append((int(recv), int(data["value"])))
    elif topic.startswith("industrial/"):
        live.append((int(recv), unix_ns(data["edge_timestamp"])))
first = {}
for recv, seq in replayed:
    first.setdefault(seq, recv)
seqs = [seq for _, seq in replayed]
firsts = [seq for seq in dict.fromkeys(seqs)]
missing = backlog - len(first)
duplicates = len(replayed) - len(first)
fifo = firsts == sorted(firsts)
t_first = min(first.values()) if first else 0
t_last = max(first.values()) if first else 0
during = [(r - e) / 1e6 for r, e in live if e <= t_last]
after = [(r - e) / 1e6 for r, e in live if e > t_last]
def pct(values, q):
    values = sorted(values)
    return round(values[int(q * (len(values) - 1))], 1) if values else None
cpu = {}
rss = {}
for line in open(samples):
    t, pid, seconds, kib = line.split()
    cpu.setdefault(pid, []).append((int(t), float(seconds)))
    rss[pid] = max(rss.get(pid, 0), int(kib))
def cpu_percent(pid, t0, t1):
    points = [p for p in cpu.get(pid, []) if t0 <= p[0] <= t1]
    if len(points) < 2:
        return None
    return round(100 * (points[-1][1] - points[0][1]) / ((points[-1][0] - points[0][0]) / 1e9), 1)
window = max(t_last - t_first, 1)
print(json.dumps({
    "sync": sync, "backlog": backlog, "replayed_unique": len(first), "missing": missing,
    "duplicates": duplicates, "fifo": fifo,
    "time_to_first_s": round((t_first - start_ns) / 1e9, 3),
    "time_to_backlog_empty_s": round((t_last - start_ns) / 1e9, 3),
    "replay_seconds": round(window / 1e9, 3),
    "replay_messages_per_s": round(len(first) / (window / 1e9), 1) if len(first) > 1 else None,
    "live_during_replay": len(during), "live_during_p50_ms": pct(during, .5),
    "live_during_p95_ms": pct(during, .95), "live_during_max_ms": pct(during, 1),
    "live_after": len(after), "live_after_p50_ms": pct(after, .5),
    "live_after_p95_ms": pct(after, .95), "live_after_max_ms": pct(after, 1),
    "gateway_cpu_percent_replay": cpu_percent(gateway_pid, t_first, t_last),
    "broker_cpu_percent_replay": cpu_percent(broker_pid, t_first, t_last),
    "gateway_max_rss_kib": rss.get(gateway_pid), "broker_max_rss_kib": rss.get(broker_pid),
}))
'

for backlog in $backlogs; do
    for run in $(seq "$repeats"); do
        echo "==> backlog $backlog, run $run"
        pids=()
        mqtt_port="$(free_port)"
        opcua_port="$(free_port)"
        printf 'listener %s 127.0.0.1\nallow_anonymous true\npersistence false\nlog_dest none\n' \
            "$mqtt_port" >"$work/mosquitto.conf"
        "$mosquitto" -c "$work/mosquitto.conf" &
        broker=$!
        pids+=("$broker")
        (cd "$repo/simulator" && PYTHONPATH=src exec "$python" -m plant_simulator --host 127.0.0.1 \
            --port "$opcua_port" --log-format text --log-level WARNING) >"$work/simulator.log" 2>&1 &
        pids+=("$!")
        wait_port "$mqtt_port" 10
        wait_port "$opcua_port" 30

        store="$dir/e2e-store.db"
        "$bench" prefill path="$store" messages="$backlog" >"$work/prefill.json"
        sed -e "s#opc.tcp://plant-simulator:4840#opc.tcp://127.0.0.1:$opcua_port#" \
            -e "s#host: \"mosquitto\"#host: \"127.0.0.1\"#" -e "s#port: 1883#port: $mqtt_port#" \
            -e "s#/var/lib/ieg/store.db#$store#" -e 's#ieg-gateway-01#ieg-bench-gateway#' \
            -e "s#sync: full #sync: $sync #" \
            "$repo/configs/gateway.persistence.example.yaml" >"$work/gateway.yaml"

        : >"$work/received.txt.count"
        "$bench" subscribe port="$mqtt_port" out="$work/received.txt" >"$work/subscriber.log" 2>&1 &
        subscriber=$!
        pids+=("$subscriber")
        for _ in $(seq 100); do grep -q subscribed "$work/subscriber.log" && break; sleep 0.05; done

        start_ns="$(date +%s%N)"
        IEG_LOG_LEVEL=info "$gateway" "$work/gateway.yaml" >"$work/gateway.log" 2>&1 &
        gateway_pid=$!
        pids+=("$gateway_pid")
        python3 -c "$SAMPLER" "$gateway_pid" "$broker" >"$work/samples.txt" &
        pids+=("$!")

        deadline=$((SECONDS + 120 + backlog / 500))
        until grep -q 'event=store_forward_exit' "$work/gateway.log"; do
            ((SECONDS < deadline)) || { tail -20 "$work/gateway.log"; exit 1; }
            kill -0 "$gateway_pid" 2>/dev/null || { tail -20 "$work/gateway.log"; exit 1; }
            sleep 0.2
        done
        sleep 5 # live telemetry after the backlog
        kill -TERM "$gateway_pid"
        wait "$gateway_pid" || { echo "gateway exit code $?"; exit 1; }
        sleep 0.5 # last messages reach the receiver
        kill -TERM "$subscriber"
        wait "$subscriber"
        python3 -c "$ANALYZE" "$work/received.txt" "$work/samples.txt" "$start_ns" "$backlog" \
            "$gateway_pid" "$broker" "$sync" >>"$out/e2e.jsonl"
        tail -1 "$out/e2e.jsonl"
        for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
        for pid in "${pids[@]}"; do wait "$pid" 2>/dev/null || true; done
        pids=()
        rm -f "$store" "$store-wal" "$store-shm"
    done
done
