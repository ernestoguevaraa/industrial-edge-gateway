#!/usr/bin/env bash
# Smoke test of the MVP 4 FINS/UDP Compose demo (compose.fins.yaml): the Omron FINS/UDP PLC
# simulator polled by the gateway (configs/gateway.fins.demo.yaml) through one Mosquitto broker.
#
# Host prerequisites: Docker (with the Compose plugin) and Bash only. JSON is parsed with the
# Python interpreter inside the fins-simulator container.
#
# Runs as its own Compose project with random loopback host ports, so it does not interfere with
# a running demo. Verifies that:
#   1. the gateway starts its FINS source (log) and reaches the simulator and MQTT;
#   2. exactly the 10 expected topics arrive; every payload has the expected asset/tag/unit,
#      "protocol": "fins_udp", "quality": "GOOD", "source_timestamp": null, and a value and JSON
#      type that match the simulator's documented register map (both word orders, signs, scales,
#      bits);
#   3. a fault scenario loaded at runtime (SIGHUP, no restart) that answers the second read block
#      with FINS end code 0x1103 stops exactly that block's topics, is reported per point with the
#      raw end code, leaves the first block publishing and the source Connected; reloading the
#      no-fault scenario brings the block back;
#   4. a silent PLC (simulator paused) makes the source Disconnected, and after it resumes the same
#      gateway process publishes fresh data again (backlogged requests answered late are
#      discarded, values stay valid);
#   5. after the simulator container is recreated with another IP address, the same gateway
#      process resolves "fins-simulator" again and publishes fresh data;
#   6. after a Mosquitto restart, fresh telemetry flows again;
#   7. the gateway and the simulator stop on SIGTERM with exit code 0 within the grace period.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
# shellcheck source=scripts/lib/output-contains.sh
source scripts/lib/output-contains.sh

readonly PROJECT="${IEG_SMOKE_PROJECT:-ieg-smoke-fins}"
readonly TOPIC_TIMEOUT_S=120 # safety bound for the subscriber; it is stopped explicitly
readonly STOP_GRACE_S=15
readonly RECOVERY_TIMEOUT_S=60 # bound for fresh telemetry after each disturbance
readonly LOG_TIMEOUT_S=40      # the gateway logs its telemetry summary every 10 s
readonly SOURCE_ID=press03-cj2
readonly ACTIVE_SCENARIO=/etc/fins-simulator/scenarios/none.json # FINS_SIM_SCENARIO in the demo

export IEG_MQTT_HOST_PORT=0 # random loopback ports
export IEG_FINS_HOST_PORT=0
export IEG_FINS_SCENARIO=none

compose() { docker compose -f compose.fins.yaml -p "$PROJECT" "$@"; }

work="$(mktemp -d)"
sub_pid=""
placeholder="" # container holding the simulator's old address during the recreation phase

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
        if [[ -f "$work/fins-simulator-first.log" ]]; then
            echo "---- first fins-simulator container (before the recreation)" >&2
            tail -n 20 "$work/fins-simulator-first.log" >&2
        fi
    fi
    if [[ -n "$placeholder" ]]; then # not a Compose service: `down` would not remove it
        docker rm -f "$placeholder" >/dev/null 2>&1 || true
    fi
    compose down --remove-orphans >/dev/null 2>&1 || true
    rm -rf "$work"
    exit "$status"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# Starts mosquitto_sub on industrial/# writing to $1 and returns once it is subscribed, proven
# by receiving a probe published outside industrial/ (retried, e.g. while the broker restarts).
start_subscriber() {
    local file="$1"
    : >"$file"
    compose exec -T mosquitto mosquitto_sub -t 'industrial/#' -t 'smoke/probe' -v \
        -W "$TOPIC_TIMEOUT_S" >"$file" 2>"$work/subscriber.err" &
    sub_pid=$!
    for _ in $(seq 1 100); do
        grep -q '^smoke/probe ' "$file" && return 0
        if ! kill -0 "$sub_pid" 2>/dev/null; then # broker not accepting yet: start again
            wait "$sub_pid" 2>/dev/null || true
            compose exec -T mosquitto mosquitto_sub -t 'industrial/#' -t 'smoke/probe' -v \
                -W "$TOPIC_TIMEOUT_S" >"$file" 2>"$work/subscriber.err" &
            sub_pid=$!
        fi
        compose exec -T mosquitto mosquitto_pub -t smoke/probe -m ready >/dev/null 2>&1 || true
        sleep 0.2
    done
    fail "subscriber did not become ready"
}

gateway_id=""
gateway_started_at=""
assert_same_gateway_running() {
    local id state
    id="$(compose ps -q edge-gateway)"
    [[ "$id" == "$gateway_id" ]] || fail "edge-gateway container changed ($gateway_id -> $id)"
    state="$(docker inspect -f '{{.State.Running}} {{.State.StartedAt}} {{.RestartCount}}' "$id")"
    [[ "$state" == "true $gateway_started_at 0" ]] ||
        fail "edge-gateway is not the same running process (state: $state)"
}

utc_now() { date -u +%Y-%m-%dT%H:%M:%S.%3NZ; }

simulator_address() {
    docker inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' \
        "$(compose ps -q fins-simulator)"
}

# Only while fins-simulator runs (it provides the Python interpreter).
pyrun() { compose exec -T fins-simulator python -c "$@"; }

readonly PREFIX=industrial/site01/line01/press03
readonly TAGS=(state pressure production_count cycle_time ram_position running door_closed alarm
    heartbeat motor_power)
# Read blocks of configs/gateway.fins.demo.yaml: D29001..D29008 and D29010..D29013.
readonly BLOCK1_TOPICS=("$PREFIX/pressure" "$PREFIX/ram_position" "$PREFIX/production_count")
readonly BLOCK2_TOPICS=("$PREFIX/heartbeat" "$PREFIX/door_closed" "$PREFIX/motor_power")

# The payload contract shared with the process-level test (scripts/fins/telemetry_check.py:
# validate, consistency, fresh, silent), run by the simulator container's Python; stdin is a
# mosquitto_sub -v capture.
CHECKER="$(<scripts/fins/telemetry_check.py)"
readonly CHECKER
check() { pyrun "$CHECKER" "$@"; }

# Waits until every topic in the arguments has fresh telemetry in $1 (later than $2).
wait_for_fresh() {
    local file="$1" since="$2"
    shift 2
    local deadline=$((SECONDS + RECOVERY_TIMEOUT_S))
    local status
    while true; do
        status=0
        check fresh --since "$since" "$@" <"$file" >"$work/freshness.txt" 2>&1 || status=$?
        ((status == 0)) && break
        ((status == 1)) || fail "$(cat "$work/freshness.txt")"
        ((SECONDS < deadline)) || fail "no fresh telemetry on $* within ${RECOVERY_TIMEOUT_S}s"
        sleep 1
    done
    cat "$work/freshness.txt"
}

require_log() { # $1 = logs, then extended regular expressions that must match
    local logs="$1" pattern
    shift
    for pattern in "$@"; do
        grep -Eq "$pattern" <<<"$logs" || fail "gateway log lacks '$pattern'"
    done
}

# Waits until the gateway log since $1 matches the extended regular expression $2.
wait_for_gateway_log() {
    local since="$1" pattern="$2"
    local deadline=$((SECONDS + LOG_TIMEOUT_S))
    until grep -Eq "$pattern" <<<"$(compose logs --no-color --since "$since" edge-gateway)"; do
        ((SECONDS < deadline)) || fail "gateway log lacks '$pattern' within ${LOG_TIMEOUT_S}s"
        sleep 1
    done
}

# Number of "scenario_loaded" events in the simulator log.
scenarios_loaded() {
    local logs
    logs="$(compose logs --no-color fins-simulator)"
    grep -c '"event": "scenario_loaded"' <<<"$logs" || true
}

# Copies scenario file $1 over the simulator's active scenario and reloads it (SIGHUP); returns
# once the simulator logged a new scenario_loaded event with the file's description.
load_scenario() {
    local file="$1" description before logs
    description="$(sed -n 's/.*"description": "\([^"]*\)".*/\1/p' "$file")"
    before="$(scenarios_loaded)"
    compose cp "$file" "fins-simulator:$ACTIVE_SCENARIO" >/dev/null
    compose kill -s HUP fins-simulator >/dev/null
    local deadline=$((SECONDS + 10))
    until (($(scenarios_loaded) > before)); do
        ((SECONDS < deadline)) || fail "fins-simulator did not reload its scenario ($file)"
        sleep 0.5
    done
    logs="$(compose logs --no-color fins-simulator)"
    [[ "$(grep '"event": "scenario_loaded"' <<<"$logs" | tail -n 1)" == *"\"description\": \"$description\""* ]] ||
        fail "fins-simulator loaded another scenario than $file"
}

topics_seen() {
    local missing=0 tag
    for tag in "${TAGS[@]}"; do
        grep -q "^$PREFIX/$tag " "$work/messages.txt" || missing=$((missing + 1))
    done
    return "$missing"
}

echo "==> building images"
compose build

echo "==> starting mosquitto and fins-simulator"
compose up -d --wait mosquitto fins-simulator

echo "==> subscribing to industrial/# (before the gateway starts)"
start_subscriber "$work/messages.txt"

echo "==> starting edge-gateway with the FINS demo configuration"
compose up -d edge-gateway
gateway_id="$(compose ps -q edge-gateway)"
gateway_started_at="$(docker inspect -f '{{.State.StartedAt}}' "$gateway_id")"

echo "==> waiting for the 10 FINS topics"
deadline=$((SECONDS + TOPIC_TIMEOUT_S - 10))
until topics_seen; do
    ((SECONDS < deadline)) || fail "not all expected topics arrived within the time bound"
    kill -0 "$sub_pid" 2>/dev/null || fail "subscriber exited early: $(cat "$work/subscriber.err")"
    sleep 1
done
sleep 3 # a few more poll cycles
stop_subscriber

echo "==> validating payloads, values, types, topics and per-read consistency"
check validate --exact <"$work/messages.txt" || fail "payload validation failed"
check consistency <"$work/messages.txt" || fail "inconsistent values within a read"

echo "==> checking gateway logs"
require_log "$(compose logs --no-color edge-gateway)" \
    'event=started sources=1 ' \
    "event=source_started source_id=$SOURCE_ID protocol=fins_udp target=fins-simulator:9600 items=10" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Connected" \
    'component=mqtt .*state=Connected'

echo "==> loading the end-codes scenario at runtime (SIGHUP): block 2 fails with 0x1103"
start_subscriber "$work/end-codes.txt"
reloaded="$(utc_now)"
load_scenario fins-simulator/scenarios/end-codes.json
wait_for_gateway_log "$reloaded" \
    "event=no_value_updates source_id=$SOURCE_ID asset=site01\.line01\.press03 tag=heartbeat .*last_status=0x00001103 diagnostic=\"fins_end_code_0x1103\""
quiet_since="$(utc_now)" # every block-2 poll after this point has failed
sleep 4
stop_subscriber
check fresh --since "$quiet_since" "${BLOCK1_TOPICS[@]}" <"$work/end-codes.txt" ||
    fail "block 1 (D29001..D29008) stopped publishing during the end-code fault"
check silent --since "$quiet_since" "${BLOCK2_TOPICS[@]}" <"$work/end-codes.txt" ||
    fail "block 2 (D29010..D29013) was published although every read failed"
logs="$(compose logs --no-color --since "$reloaded" edge-gateway)"
! grep -Eq 'component=fins_udp .*state=Disconnected' <<<"$logs" ||
    fail "an end code must not disconnect the source (the PLC answered)"
! grep -Eq 'event=no_value_updates .* tag=(pressure|ram_position|production_count) ' <<<"$logs" ||
    fail "block 1 points were reported without value during the block 2 fault"

echo "==> reloading the no-fault scenario: block 2 must publish again"
start_subscriber "$work/recovered.txt"
load_scenario fins-simulator/scenarios/none.json
since="$(utc_now)"
wait_for_fresh "$work/recovered.txt" "$since" "${BLOCK2_TOPICS[@]}"
stop_subscriber

echo "==> pausing fins-simulator (silent PLC): Disconnected, then recovery after unpause"
start_subscriber "$work/outage.txt"
window_start="$(utc_now)"
compose pause fins-simulator >/dev/null
wait_for_gateway_log "$window_start" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: "
sleep 5 # several failed cycles: the source backs off
compose unpause fins-simulator >/dev/null
since="$(utc_now)"
wait_for_fresh "$work/outage.txt" "$since" "${BLOCK1_TOPICS[@]}" "${BLOCK2_TOPICS[@]}"
sleep 2
stop_subscriber
# Since the window start: a request in flight during the pause can be answered right after it.
wait_for_gateway_log "$window_start" "component=fins_udp source_id=$SOURCE_ID .*state=Connected"
check validate --exact <"$work/outage.txt" || fail "invalid payloads around the PLC outage"
check consistency <"$work/outage.txt" || fail "inconsistent values around the PLC outage"
assert_same_gateway_running

echo "==> recreating fins-simulator with another IP address: the gateway must find it again"
old_address="$(simulator_address)"
start_subscriber "$work/recreated.txt"
window_start="$(utc_now)"
compose stop -t 10 fins-simulator >/dev/null
# Its logs disappear with the container: kept for the final checks (and the diagnostics).
compose logs --no-color fins-simulator >"$work/fins-simulator-first.log"
grep -q '"event": "stopped"' "$work/fins-simulator-first.log" ||
    fail "the first fins-simulator container did not log a clean stop on SIGTERM"
compose rm --force fins-simulator >/dev/null
# Holds the freed address, so the new container gets another one whatever Docker's allocation.
placeholder="$(docker run -d --rm --network "${PROJECT}_default" --entrypoint sleep \
    ieg/fins-simulator:mvp4 300)"
compose up -d --wait --no-deps fins-simulator
new_address="$(simulator_address)"
docker rm -f "$placeholder" >/dev/null
placeholder=""
echo "    fins-simulator address: $old_address -> $new_address"
[[ -n "$new_address" && "$new_address" != "$old_address" ]] ||
    fail "the recreated simulator kept its address; the test does not exercise a new address"
since="$(utc_now)"
wait_for_fresh "$work/recreated.txt" "$since" "${BLOCK1_TOPICS[@]}" "${BLOCK2_TOPICS[@]}"
stop_subscriber
wait_for_gateway_log "$window_start" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: "
wait_for_gateway_log "$window_start" "component=fins_udp source_id=$SOURCE_ID .*state=Connected"
assert_same_gateway_running

echo "==> restarting mosquitto: FINS telemetry must flow again"
before="$(utc_now)"
compose restart mosquitto >/dev/null
since="$(utc_now)"
start_subscriber "$work/mqtt-restart.txt"
wait_for_fresh "$work/mqtt-restart.txt" "$since" "${BLOCK1_TOPICS[@]}" "${BLOCK2_TOPICS[@]}"
stop_subscriber
assert_same_gateway_running
require_log "$(compose logs --no-color --since "$before" edge-gateway)" \
    '\[mqtt\] event=connection_lost' '\[mqtt\] event=connected'

echo "==> stopping edge-gateway with SIGTERM"
assert_same_gateway_running
container="$gateway_id"
start=$SECONDS
compose stop -t "$STOP_GRACE_S" edge-gateway >/dev/null
elapsed=$((SECONDS - start))
exit_code="$(docker inspect -f '{{.State.ExitCode}}' "$container")"
gateway_logs="$(compose logs --no-color edge-gateway)"
((exit_code == 0)) || fail "gateway exit code $exit_code (137 means it was killed after the grace period)"
((elapsed < STOP_GRACE_S)) || fail "gateway took ${elapsed}s to stop"
require_log "$gateway_logs" 'event=shutdown_requested signal=SIGTERM' 'event=stopped'
echo "    exit code 0 after ${elapsed}s"

echo "==> stopping fins-simulator with SIGTERM"
simulator="$(compose ps -q fins-simulator)"
compose stop -t 10 fins-simulator >/dev/null
exit_code="$(docker inspect -f '{{.State.ExitCode}}' "$simulator")"
((exit_code == 0)) || fail "fins-simulator exit code $exit_code"
output_contains '"event": "stopped"' compose logs --no-color fins-simulator ||
    fail "fins-simulator did not log a clean stop on SIGTERM"
# Both simulator containers: the first one's saved logs and the recreated one's.
! grep -q '"event": "command_rejected"' "$work/fins-simulator-first.log" ||
    fail "the gateway sent a FINS command other than Memory Area Read (first simulator)"
status=0
output_contains '"event": "command_rejected"' compose logs --no-color fins-simulator || status=$?
((status == 1)) || fail "the gateway sent a FINS command other than Memory Area Read (or logs failed)"

echo "PASS: MVP 4 FINS/UDP Compose demo smoke test"
