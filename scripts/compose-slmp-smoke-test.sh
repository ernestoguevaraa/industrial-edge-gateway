#!/usr/bin/env bash
# Smoke test of the MVP 5 SLMP Compose demo (compose.slmp.yaml): SLMP PLC simulator -> gateway ->
# Mosquitto, all as containers built from this repository.
#
# Host prerequisites: Docker (with the Compose plugin) and Bash only. JSON is checked with the
# Python interpreter inside the slmp-simulator container (scripts/slmp/telemetry_validator.py,
# standard library only).
#
# Runs as its own Compose project with random loopback host ports, so it does not interfere with
# a running demo. Verifies that:
#   1. the images build; the simulator's image HEALTHCHECK (a real SLMP Device Read) reports the
#      container healthy, and the containers run as their non-root users;
#   2. the gateway starts its SLMP source (log) and connects to the PLC and to MQTT;
#   3. exactly the 9 SLMP topics arrive and every payload matches the simulator's register map
#      (asset/tag/unit, "protocol": "slmp_tcp", GOOD, "source_timestamp": null, values and JSON
#      types);
#   4. after a restart of the simulator (a clean SIGTERM stop; it is started again only once the
#      gateway has reported it Disconnected), the same gateway process reconnects and publishes
#      fresh, valid data, and the simulator is healthy again;
#   5. the gateway container stops on SIGTERM with exit code 0 within the grace period.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
# shellcheck source=scripts/lib/output-contains.sh
source scripts/lib/output-contains.sh

readonly PROJECT="${IEG_SMOKE_PROJECT:-ieg-smoke-slmp}"
readonly TOPIC_TIMEOUT_S=90 # safety bound for the subscriber; it is stopped explicitly
readonly STOP_GRACE_S=15
readonly RECOVERY_TIMEOUT_S=60 # bound for reconnect + fresh telemetry after the restart
readonly DISCONNECT_TIMEOUT_S=30 # bound for the gateway to report the stopped simulator
readonly HEALTH_TIMEOUT_S=60
readonly ALL_TAGS=(state temperature bottle_count fill_volume running alarm line_speed_delta
    nozzle_pressure heartbeat)

export IEG_MQTT_HOST_PORT=0 # random loopback ports
export IEG_SLMP_HOST_PORT=0

compose() { docker compose -f compose.slmp.yaml -p "$PROJECT" "$@"; }

work="$(mktemp -d)"
sub_pid=""
VALIDATOR="$(cat scripts/slmp/telemetry_validator.py)"
readonly VALIDATOR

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
        compose logs --no-color --tail=60 >&2 || true
        echo "FAIL: MVP 5 SLMP Compose demo smoke test" >&2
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
# by receiving a probe published outside industrial/ (retried, e.g. while the broker starts).
start_subscriber() {
    local file="$1"
    : >"$file"
    compose exec -T mosquitto mosquitto_sub -t 'industrial/#' -t 'smoke/probe' -v \
        -W "$TOPIC_TIMEOUT_S" >"$file" 2>"$work/subscriber.err" &
    sub_pid=$!
    for _ in $(seq 1 100); do
        grep -q '^smoke/probe ' "$file" && return 0
        if ! kill -0 "$sub_pid" 2>/dev/null; then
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

# Runs the telemetry validator inside the simulator container: validate | fresh SINCE TAG...
validate() { compose exec -T slmp-simulator python -c "$VALIDATOR" "$@"; }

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

wait_healthy() { # $1 = service
    local id status deadline=$((SECONDS + HEALTH_TIMEOUT_S))
    id="$(compose ps -q "$1")"
    until [[ "$(docker inspect -f '{{.State.Health.Status}}' "$id")" == healthy ]]; do
        status="$(docker inspect -f '{{.State.Health.Status}}' "$id")"
        ((SECONDS < deadline)) || fail "$1 is $status, not healthy, after ${HEALTH_TIMEOUT_S}s"
        sleep 1
    done
}

utc_now() { date -u +%Y-%m-%dT%H:%M:%S.%3NZ; }

require_log() { # $1 = logs, then extended regular expressions that must match
    local logs="$1" pattern
    shift
    for pattern in "$@"; do
        grep -Eq "$pattern" <<<"$logs" || fail "gateway log lacks '$pattern'"
    done
}

echo "==> building images"
compose build

echo "==> starting mosquitto and slmp-simulator (waits for their health checks)"
compose up -d --wait mosquitto slmp-simulator
wait_healthy slmp-simulator
compose exec -T slmp-simulator python -m slmp_simulator.healthcheck ||
    fail "the simulator's health check command failed"
[[ "$(compose exec -T slmp-simulator id -u)" == 10004 ]] || fail "slmp-simulator does not run as uid 10004"
echo "    slmp-simulator healthy (real SLMP read), running as uid 10004"

echo "==> subscribing to industrial/# (before the gateway starts)"
start_subscriber "$work/messages.txt"

echo "==> starting edge-gateway with configs/gateway.slmp.example.yaml"
compose up -d edge-gateway
gateway_id="$(compose ps -q edge-gateway)"
gateway_started_at="$(docker inspect -f '{{.State.StartedAt}}' "$gateway_id")"
[[ "$(docker inspect -f '{{.Config.User}}' "$gateway_id")" == gateway ]] ||
    fail "edge-gateway does not run as user gateway"

echo "==> waiting for the 9 SLMP topics"
deadline=$((SECONDS + TOPIC_TIMEOUT_S - 10))
until validate validate <"$work/messages.txt" >"$work/validation.txt" 2>&1; do
    ((SECONDS < deadline)) || { cat "$work/validation.txt"; fail "not all topics arrived with valid payloads"; }
    kill -0 "$sub_pid" 2>/dev/null || fail "subscriber exited early: $(cat "$work/subscriber.err")"
    sleep 1
done
sleep 3 # a few more poll cycles, all validated below
stop_subscriber

echo "==> validating topics, payloads, protocol and values"
validate validate <"$work/messages.txt" || fail "payload validation failed"

echo "==> checking gateway logs"
require_log "$(compose logs --no-color edge-gateway)" \
    'event=started sources=1 ' \
    'event=source_started source_id=line2-fx5u protocol=slmp_tcp target=slmp-simulator:5000 items=9' \
    'component=slmp_tcp source_id=line2-fx5u .*state=Connected' \
    'component=mqtt .*state=Connected'

echo "==> restarting slmp-simulator: the gateway must reconnect and publish fresh data"
start_subscriber "$work/restart.txt"
before="$(utc_now)"
# Stop, wait for Disconnected, then start: with `compose restart` the simulator can be back before
# the next poll, and the gateway then reconnects within that poll without ever being Disconnected
# (a connection closed between polls is not a failure; see docs/MVP5_SLMP_DESIGN.md).
compose stop slmp-simulator >/dev/null
deadline=$((SECONDS + DISCONNECT_TIMEOUT_S))
until grep -Eq 'component=slmp_tcp source_id=line2-fx5u .*state=Disconnected' \
    <<<"$(compose logs --no-color --since "$before" edge-gateway)"; do
    ((SECONDS < deadline)) || fail "gateway did not report the stopped simulator as Disconnected"
    sleep 0.5
done
echo "    gateway reported the simulator as Disconnected"
compose start slmp-simulator >/dev/null
since="$(utc_now)"
deadline=$((SECONDS + RECOVERY_TIMEOUT_S))
until validate fresh "$since" "${ALL_TAGS[@]}" <"$work/restart.txt" >"$work/fresh.txt" 2>&1; do
    ((SECONDS < deadline)) || { cat "$work/fresh.txt"; fail "no fresh telemetry after the restart"; }
    sleep 1
done
cat "$work/fresh.txt"
stop_subscriber
validate validate <"$work/restart.txt" || fail "payload validation failed after the restart"
assert_same_gateway_running
require_log "$(compose logs --no-color --since "$before" edge-gateway)" \
    'component=slmp_tcp source_id=line2-fx5u .*state=Disconnected' \
    'component=slmp_tcp source_id=line2-fx5u .*state=Connected'
# Not `compose logs | grep -q`: under pipefail, grep's early exit makes compose fail with SIGPIPE.
output_contains '"event": "stopped"' compose logs --no-color slmp-simulator ||
    fail "slmp-simulator did not log a clean stop on SIGTERM"
wait_healthy slmp-simulator
echo "    slmp-simulator healthy again"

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

echo "PASS: MVP 5 SLMP Compose demo smoke test"
