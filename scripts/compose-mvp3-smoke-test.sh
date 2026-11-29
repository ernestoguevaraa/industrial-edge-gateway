#!/usr/bin/env bash
# Smoke test of the MVP 3 store-and-forward Compose demo (compose.persistence.yaml): OPC UA plant
# simulator, gateway with its SQLite message store in the named volume gateway-store, Mosquitto.
#
# Host prerequisites: Docker (with the Compose plugin) and Bash only. JSON and SQLite are read
# with the Python interpreter of the plant-simulator image.
#
# IEG_SMOKE_ARTIFACTS=<dir> keeps the store snapshots and subscriber captures in <dir>.
#
# Runs as its own Compose project (unique per run) with random loopback host ports and its own
# volume, removed at the end. The store is inspected only while the gateway is stopped: it holds
# the file with an exclusive lock and keeps the write-ahead log index in memory, and a clean stop
# checkpoints and removes the log, so a stopped store is complete and consistent. Cycle:
#   A/B  stack up; normal publishing of the 7 configured topics.
#   C/D  Mosquitto stopped; the gateway keeps acquiring and stores the telemetry.
#   E    gateway stopped (SIGTERM, exit 0): snapshot 1 of the store, which must hold messages.
#   F/G  gateway recreated (new container, same volume) while the broker is still down; it
#        reopens the backlog and stores more; stopped again: snapshot 2 must contain snapshot 1
#        unchanged (same ids, topics, payloads, timestamps) followed by newer messages.
#   H/I  Mosquitto restored, a subscriber attached, then the gateway started: it replays.
#   J    every message of snapshot 2 arrives with the identical topic and payload (so the same
#        source_timestamp and edge_timestamp), in store-id (FIFO) order, before any newer
#        telemetry; duplicates are allowed (at-least-once) and reported; none may be missing.
#   K    gateway stopped: snapshot 3 must be an empty store.
#   L    the store file passes an integrity check and the gateway reopens it (backlog 0) and
#        stops cleanly again.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
# shellcheck source=scripts/lib/output-contains.sh
source scripts/lib/output-contains.sh

readonly PROJECT="${IEG_SMOKE_PROJECT:-ieg-smoke-mvp3-$$}"
readonly STARTUP_TIMEOUT_S=90 # all topics after the first start
readonly REPLAY_TIMEOUT_S=90  # every stored message published after the broker is back
readonly OUTAGE_S=6           # telemetry acquired per gateway run while the broker is down
readonly MIN_STORED=10        # messages snapshot 1 must hold (about 3 per second are acquired)
readonly STOP_GRACE_S=15
readonly SIMULATOR_IMAGE=ieg/plant-simulator:mvp1 # built by `compose build` (compose.yaml)

export IEG_MQTT_HOST_PORT=0 # random loopback ports
export IEG_OPCUA_HOST_PORT=0

compose() { docker compose -f compose.persistence.yaml -p "$PROJECT" "$@"; }

work="$(mktemp -d)"
sub_pid=""

stop_subscriber() {
    if [[ -n "$sub_pid" ]]; then
        compose exec -T mosquitto pkill -x mosquitto_sub >/dev/null 2>&1 || true
        kill "$sub_pid" >/dev/null 2>&1 || true
        wait "$sub_pid" 2>/dev/null || true
        sub_pid=""
    fi
}

cleanup() {
    local status=$?
    stop_subscriber
    if ((status != 0)); then
        echo "---- diagnostics (project $PROJECT) ----" >&2
        compose ps -a >&2 || true
        compose logs --no-color --tail=80 >&2 || true
    fi
    compose down -v --remove-orphans >/dev/null 2>&1 || true # -v: this run's store volume
    if [[ -n "${IEG_SMOKE_ARTIFACTS:-}" ]]; then # keep snapshots and captures for diagnosis
        mkdir -p "$IEG_SMOKE_ARTIFACTS" && cp -r "$work/." "$IEG_SMOKE_ARTIFACTS/" || true
    fi
    rm -rf "$work"
    exit "$status"
}
trap cleanup EXIT
# Without this, SIGINT/SIGTERM (e.g. a cancelled CI job) would end the shell without the EXIT
# trap and leave this run's containers and volume behind.
trap 'exit 130' INT TERM

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# Starts mosquitto_sub (QoS 1) on industrial/# writing to $1 and returns once it is subscribed,
# proven by receiving a probe published outside industrial/.
start_subscriber() {
    local file="$1"
    : >"$file"
    compose exec -T mosquitto mosquitto_sub -q 1 -t 'industrial/#' -t 'smoke/probe' -v \
        -W "$((REPLAY_TIMEOUT_S + 60))" >"$file" 2>"$work/subscriber.err" &
    sub_pid=$!
    for _ in $(seq 1 100); do
        grep -q '^smoke/probe ' "$file" && return 0
        if ! kill -0 "$sub_pid" 2>/dev/null; then # broker not accepting yet: start again
            wait "$sub_pid" 2>/dev/null || true
            compose exec -T mosquitto mosquitto_sub -q 1 -t 'industrial/#' -t 'smoke/probe' -v \
                -W "$((REPLAY_TIMEOUT_S + 60))" >"$file" 2>"$work/subscriber.err" &
            sub_pid=$!
        fi
        compose exec -T mosquitto mosquitto_pub -t smoke/probe -m ready >/dev/null 2>&1 || true
        sleep 0.2
    done
    fail "subscriber did not become ready"
}

# Python in the plant-simulator image with the store volume (read-only) and $work (read-only).
store_volume=""
pytool() {
    docker run --rm --network none --user 0 --entrypoint python \
        -v "$store_volume:/store:ro" -v "$work:/work:ro" "$SIMULATOR_IMAGE" "$@"
}

# Prints the stored messages of the stopped gateway's store as JSON lines (id order).
readonly SNAPSHOT='
import json, os, sqlite3, sys
path = "/store/store.db"
for suffix in ("-wal", "-journal"):
    if os.path.exists(path + suffix):
        sys.exit(f"{path}{suffix} exists: the store was not closed cleanly")
db = sqlite3.connect(f"file:{path}?mode=ro&immutable=1", uri=True)
check = db.execute("PRAGMA quick_check").fetchone()[0]
version = db.execute("PRAGMA user_version").fetchone()[0]
if check != "ok" or version != 1:
    sys.exit(f"store integrity {check!r}, schema version {version}")
for row in db.execute("SELECT id, topic, payload, created_at_ms, attempts "
                      "FROM pending_messages ORDER BY id"):
    print(json.dumps({"id": row[0], "topic": row[1], "payload": bytes(row[2]).decode(),
                      "created_at_ms": row[3], "attempts": row[4]}))
'

# argv: snapshot file in /work. Checks one snapshot on its own: ids strictly increasing, every
# payload valid telemetry JSON whose edge_timestamp is the stored creation time, and creation
# times never decreasing in id order (the store is a FIFO of acquisition order).
readonly SNAPSHOT_CHECK='
import json, sys
from datetime import datetime, timedelta, timezone
rows = [json.loads(line) for line in open("/work/" + sys.argv[1])]
errors = []
for previous, row in zip([None] + rows, rows):
    data = json.loads(row["payload"])
    for key in ("asset", "tag", "value", "quality", "source_timestamp", "edge_timestamp"):
        if key not in data:
            errors.append(f"id {row["id"]}: payload lacks {key}")
    seconds, millis = divmod(row["created_at_ms"], 1000)
    edge = datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(seconds=seconds)
    if data.get("edge_timestamp") != edge.strftime("%Y-%m-%dT%H:%M:%S.") + f"{millis:03d}Z":
        errors.append(f"id {row["id"]}: edge_timestamp {data.get("edge_timestamp")} != created_at")
    if previous and (row["id"] <= previous["id"] or row["created_at_ms"] < previous["created_at_ms"]):
        errors.append(f"id {row["id"]}: not in FIFO order after id {previous["id"]}")
for error in errors[:20]:
    print("  " + error)
print(f"  {len(rows)} stored messages, ids {rows[0]["id"] if rows else "-"}..{rows[-1]["id"] if rows else "-"}")
sys.exit(1 if errors else 0)
'

# argv: older newer (snapshot files). The newer snapshot starts with every message of the older
# one, unchanged, and adds at least one newer message.
readonly PRESERVED_CHECK='
import json, sys
old = [json.loads(line) for line in open("/work/" + sys.argv[1])]
new = [json.loads(line) for line in open("/work/" + sys.argv[2])]
if new[:len(old)] != old:
    kept = {row["id"]: row for row in new}
    gone = [row["id"] for row in old if kept.get(row["id"]) != row]
    sys.exit(f"  {len(gone)} messages of the first snapshot changed or are gone, ids {gone[:10]}")
if len(new) <= len(old):
    sys.exit(f"  no message was stored after the restart ({len(old)} -> {len(new)})")
print(f"  backlog preserved across the restart: {len(old)} messages unchanged, "
      f"{len(new) - len(old)} stored afterwards (ids {new[len(old)]["id"]}..{new[-1]["id"]})")
'

# argv: snapshot capture [final]. Matches the subscriber capture ("topic payload" lines) against
# the stored messages by exact topic and payload bytes (so source_timestamp, edge_timestamp and
# value are the stored ones; a message that differs in any byte counts as missing). Exit 3 while messages are still missing (and
# not final). Otherwise checks: none missing, first deliveries in store-id order, no message that
# is not in the snapshot (newer telemetry) before the last stored one; reports duplicates.
readonly REPLAY_CHECK='
import json, sys
from collections import Counter
rows = [json.loads(line) for line in open("/work/" + sys.argv[1])]
final = len(sys.argv) > 3
key_to_index = {}
for index, row in enumerate(rows):
    key_to_index.setdefault((row["topic"], row["payload"]), index)
first, seen, newer_positions = {}, Counter(), []
position = 0
for line in open("/work/" + sys.argv[2]):
    topic, _, payload = line.rstrip("\n").partition(" ")
    if not topic.startswith("industrial/"):
        continue
    index = key_to_index.get((topic, payload))
    if index is None:
        newer_positions.append(position)
    else:
        seen[index] += 1
        first.setdefault(index, position)
    position += 1
missing = [rows[i]["id"] for i in range(len(rows)) if i not in first]
if missing and not final:
    sys.exit(3)
errors = []
if missing:
    errors.append(f"{len(missing)} stored messages never published, ids {missing[:10]}")
order = [first[i] for i in sorted(first)]
fifo = order == sorted(order)
if not fifo:
    errors.append("stored messages were published out of store-id (FIFO) order")
last_stored = max(first.values(), default=-1)
overtaking = [p for p in newer_positions if p < last_stored]
if overtaking:
    errors.append(f"{len(overtaking)} newer messages published before the end of the backlog")
duplicates = {rows[i]["id"]: n for i, n in seen.items() if n > 1}
for error in errors:
    print("  " + error)
print(f"  {len(first)}/{len(rows)} stored messages published (identical topic and payload), "
      f"FIFO order: {"yes" if fifo else "NO"}; duplicates: {sum(n - 1 for n in duplicates.values())} "
      f"{dict(list(duplicates.items())[:5]) or ""}; newer messages after the backlog: "
      f"{len(newer_positions)}")
for index in (0, len(rows) - 1):
    data = json.loads(rows[index]["payload"])
    print(f"    id {rows[index]["id"]}: {rows[index]["topic"]} edge={data["edge_timestamp"]} "
          f"source={data["source_timestamp"]} value={data["value"]}")
sys.exit(1 if errors else 0)
'

gateway_container=""
start_gateway() { # $@: extra `compose up` options; never starts Mosquitto (--no-deps)
    compose up -d --no-deps "$@" edge-gateway >/dev/null
    gateway_container="$(compose ps -q edge-gateway)"
    [[ -n "$gateway_container" ]] || fail "edge-gateway did not start"
}

stop_gateway() { # SIGTERM; must exit 0 within the grace period
    local start=$SECONDS exit_code
    compose stop -t "$STOP_GRACE_S" edge-gateway >/dev/null
    exit_code="$(docker inspect -f '{{.State.ExitCode}}' "$gateway_container")"
    ((exit_code == 0)) || fail "gateway exit code $exit_code (137: killed after the grace period)"
    ((SECONDS - start < STOP_GRACE_S)) || fail "gateway took $((SECONDS - start))s to stop"
}

gateway_logs() { docker logs "$gateway_container" 2>&1; }

wait_for_log() { # $1 = fixed text, $2 = timeout in seconds
    local deadline=$((SECONDS + $2))
    until output_contains "$1" gateway_logs; do
        ((SECONDS < deadline)) || fail "gateway log lacks '$1' after $2 s"
        sleep 0.5
    done
}

snapshot() { # $1 = output file name in $work
    pytool -c "$SNAPSHOT" >"$work/$1" 2>"$work/$1.err" ||
        fail "cannot read the store: $(cat "$work/$1.err")"
    pytool -c "$SNAPSHOT_CHECK" "$1" || fail "store snapshot $1 is inconsistent"
}

readonly TOPICS=(
    industrial/site01/line01/press01/state
    industrial/site01/line01/press01/pressure
    industrial/site01/line01/press01/cycle_time
    industrial/site01/line01/press01/production_count
    industrial/site01/line01/oven01/state
    industrial/site01/line01/oven01/temperature
    industrial/site01/line01/oven01/production_count
)
topics_seen() {
    local topic
    for topic in "${TOPICS[@]}"; do
        grep -q "^$topic " "$1" || return 1
    done
}

echo "==> building images"
compose build

echo "==> A: starting mosquitto and plant-simulator, then edge-gateway with persistence"
compose up -d --wait mosquitto plant-simulator
start_subscriber "$work/normal.txt"
start_gateway
store_volume="$(docker volume ls -q --filter "label=com.docker.compose.project=$PROJECT" \
    --filter "label=com.docker.compose.volume=gateway-store")"
[[ -n "$store_volume" ]] || fail "store volume of project $PROJECT not found"
wait_for_log 'event=store_opened path=/var/lib/ieg/store.db backlog_messages=0' 30

echo "==> B: normal publishing (all 7 topics)"
deadline=$((SECONDS + STARTUP_TIMEOUT_S))
until topics_seen "$work/normal.txt"; do
    ((SECONDS < deadline)) || fail "not all topics arrived within ${STARTUP_TIMEOUT_S}s"
    sleep 1
done
stop_subscriber
echo "    $(grep -c '^industrial/' "$work/normal.txt") messages on ${#TOPICS[@]} topics"

echo "==> C/D: stopping mosquitto; acquiring for ${OUTAGE_S}s with the broker down"
compose stop mosquitto >/dev/null
wait_for_log 'event=store_forward_enter' 30
sleep "$OUTAGE_S"

echo "==> E: stopping the gateway; snapshot 1 of the store"
stop_gateway
snapshot snap1.jsonl
stored1="$(wc -l <"$work/snap1.jsonl")"
((stored1 >= MIN_STORED)) || fail "only $stored1 messages stored during the outage"

echo "==> F/G: recreating the gateway (same volume) while the broker is still down"
start_gateway --force-recreate
wait_for_log "event=store_opened path=/var/lib/ieg/store.db backlog_messages=$stored1 " 30
wait_for_log 'event=store_forward_enter reason=backlog_at_startup' 30
sleep "$OUTAGE_S"
stop_gateway
snapshot snap2.jsonl
pytool -c "$PRESERVED_CHECK" snap1.jsonl snap2.jsonl || fail "backlog not preserved"
stored2="$(wc -l <"$work/snap2.jsonl")"

echo "==> H/I: restoring mosquitto, subscribing, then starting the gateway (replay)"
compose start mosquitto >/dev/null
start_subscriber "$work/replay.txt"
start_gateway
wait_for_log "event=store_opened path=/var/lib/ieg/store.db backlog_messages=$stored2 " 30

echo "==> J: waiting for every stored message, then checking identity, order and duplicates"
deadline=$((SECONDS + REPLAY_TIMEOUT_S))
cp "$work/replay.txt" "$work/replay.snapshot"
until pytool -c "$REPLAY_CHECK" snap2.jsonl replay.snapshot >"$work/replay.out"; do
    (($? == 3)) || { cat "$work/replay.out"; fail "replay check failed"; }
    ((SECONDS < deadline)) || {
        pytool -c "$REPLAY_CHECK" snap2.jsonl replay.snapshot final || true
        fail "the backlog was not published within ${REPLAY_TIMEOUT_S}s"
    }
    sleep 1
    cp "$work/replay.txt" "$work/replay.snapshot"
done
wait_for_log 'event=store_forward_exit' 30
sleep 2 # some live telemetry after the backlog, so the order check has newer messages
cp "$work/replay.txt" "$work/replay.snapshot"
pytool -c "$REPLAY_CHECK" snap2.jsonl replay.snapshot final ||
    fail "the published backlog differs from the stored one"
stop_subscriber

echo "==> K: stopping the gateway; the backlog must be empty"
stop_gateway
snapshot snap3.jsonl
stored3="$(wc -l <"$work/snap3.jsonl")"
((stored3 == 0)) || fail "$stored3 messages left in the store after the replay"

echo "==> L: reopening the store with the gateway"
start_gateway
wait_for_log 'event=store_opened path=/var/lib/ieg/store.db backlog_messages=0 ' 30
wait_for_log 'component=mqtt target=mosquitto:1883 state=Connected' 30
stop_gateway
output_contains 'event=stopped' gateway_logs || fail "gateway did not log event=stopped"
snapshot snap4.jsonl

echo "    backlog: before replay $stored2 (snapshot 1: $stored1), after replay $stored3"
echo "PASS: MVP 3 store-and-forward Compose smoke test"
