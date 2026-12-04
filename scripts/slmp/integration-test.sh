#!/usr/bin/env bash
# Final integration test of the Mitsubishi SLMP acquisition (MVP 5), without Docker.
#
#   scripts/slmp/integration-test.sh [build-dir]          (default: build)
#
# Stages (each must pass; the script ends with "PASS: SLMP integration test" or exits non-zero
# with "FAIL: <reason>" and diagnostics):
#   1. prerequisites: the built gateway and test executables, Python >= 3.12, Mosquitto broker
#      and clients;
#   2. SLMP unit, component and process-level tests of the build tree (CTest, names matching
#      slmp/Slmp; IEG_REQUIRE_INTEGRATION=1, so the end-to-end tests cannot be skipped);
#   3. the SLMP simulator's own tests (pytest);
#   4. a black-box run of three independent processes -- the real gateway executable with the
#      shipped configs/gateway.slmp.example.yaml (only host/port rewritten to loopback), a real
#      Mosquitto broker and the SLMP simulator -- checked only from outside: the container
#      health-check command of the simulator, every MQTT topic and payload against the register
#      map (scripts/slmp/telemetry_validator.py), the gateway log, a PLC restart with recovery in
#      the same gateway process, and a clean SIGTERM shutdown (exit code 0).
#
# Environment (optional):
#   IEG_PYTHON          Python >= 3.12 with pytest (default: python3)
#   IEG_MOSQUITTO       mosquitto broker binary (default: mosquitto from PATH or /usr/sbin)
#   IEG_MOSQUITTO_SUB   mosquitto_sub (default: from PATH)
#   IEG_MOSQUITTO_PUB   mosquitto_pub (default: from PATH)
# Ubuntu 24.04: apt-get install mosquitto mosquitto-clients; pip install -e 'slmp-simulator[dev]'.
set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1 # keep the source tree clean

repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
build="$(cd -- "${1:-$repo/build}" 2>/dev/null && pwd)" || {
    echo "FAIL: build directory '${1:-$repo/build}' does not exist (configure and build first)" >&2
    exit 1
}
python="${IEG_PYTHON:-python3}"
mosquitto="${IEG_MOSQUITTO:-$(command -v mosquitto || echo /usr/sbin/mosquitto)}"
mosquitto_sub="${IEG_MOSQUITTO_SUB:-$(command -v mosquitto_sub || true)}"
mosquitto_pub="${IEG_MOSQUITTO_PUB:-$(command -v mosquitto_pub || true)}"
gateway="$build/gateway/gateway"
validator="$repo/scripts/slmp/telemetry_validator.py"
readonly TOPIC_TIMEOUT_S=30
readonly RECOVERY_TIMEOUT_S=60
readonly STOP_GRACE_S=15

work="$(mktemp -d)"
pids=()
stage=""
checks=0

step() { printf '\n== %s\n' "$*"; stage="$*"; }
ok() {
    checks=$((checks + 1))
    echo "  ok: $*"
}
fail() {
    echo "FAIL: $* (stage: $stage)" >&2
    exit 1
}

cleanup() {
    local status=$?
    for pid in "${pids[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    for pid in "${pids[@]}"; do
        wait "$pid" 2>/dev/null || true
    done
    if ((status != 0)); then
        for log in gateway.log simulator-1.log simulator-2.log subscriber.err; do
            if [[ -s "$work/$log" ]]; then
                echo "---- $log (last 40 lines) ----" >&2
                tail -n 40 "$work/$log" >&2
            fi
        done
        echo "" >&2
        echo "=================================================================" >&2
        echo "FAIL: SLMP integration test" >&2
        echo "=================================================================" >&2
    fi
    rm -rf "$work"
    exit "$status"
}
trap cleanup EXIT

free_port() {
    "$python" -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

utc_now() { date -u +%Y-%m-%dT%H:%M:%S.%3NZ; }

# Waits until `python -m slmp_simulator.healthcheck` (the container HEALTHCHECK command) passes.
simulator_healthy() {
    local port="$1"
    SLMP_SIM_PORT="$port" PYTHONPATH="$repo/slmp-simulator/src" \
        "$python" -m slmp_simulator.healthcheck
}

simulator_pid=""
start_simulator() { # $1 = port, $2 = log name
    PYTHONPATH="$repo/slmp-simulator/src" PYTHONUNBUFFERED=1 "$python" -m slmp_simulator \
        --host 127.0.0.1 --port "$1" --tick-ms 200 --log-format json >"$work/$2" 2>&1 &
    simulator_pid=$!
    pids+=("$simulator_pid")
    for _ in $(seq 1 100); do
        simulator_healthy "$1" && return 0
        kill -0 "$simulator_pid" 2>/dev/null || fail "simulator exited: $(cat "$work/$2")"
        sleep 0.1
    done
    fail "simulator did not become healthy on port $1"
}

sub_pid=""
start_subscriber() { # $1 = output file; returns once subscribed (a probe message arrived)
    : >"$1"
    "$mosquitto_sub" -h 127.0.0.1 -p "$mqtt_port" -t 'industrial/#' -t 'slmp-test/probe' -v \
        >"$1" 2>"$work/subscriber.err" &
    sub_pid=$!
    pids+=("$sub_pid")
    for _ in $(seq 1 100); do
        grep -q '^slmp-test/probe ' "$1" && return 0
        "$mosquitto_pub" -h 127.0.0.1 -p "$mqtt_port" -t slmp-test/probe -m ready 2>/dev/null || true
        sleep 0.1
    done
    fail "MQTT subscriber did not become ready"
}

stop_subscriber() {
    kill "$sub_pid" 2>/dev/null || true
    wait "$sub_pid" 2>/dev/null || true
}

require_log() { # $1 = file, then extended regular expressions that must match
    local file="$1" pattern
    shift
    for pattern in "$@"; do
        grep -Eq -- "$pattern" "$file" || fail "$(basename "$file") lacks '$pattern'"
    done
}

# ---- 1. Prerequisites --------------------------------------------------------------------------

step "1/4 prerequisites"
[[ -x "$gateway" ]] || fail "gateway executable not found: $gateway"
ok "gateway executable $gateway"
"$python" -c 'import sys; sys.exit(sys.version_info < (3, 12))' ||
    fail "$python is not Python >= 3.12"
ok "$("$python" --version)"
[[ -x "$mosquitto" ]] || fail "mosquitto broker not found (set IEG_MOSQUITTO)"
[[ -x "$mosquitto_sub" && -x "$mosquitto_pub" ]] ||
    fail "mosquitto_sub/mosquitto_pub not found (install mosquitto-clients)"
ok "mosquitto: $mosquitto"
command -v ctest >/dev/null || fail "ctest not found"
slmp_tests="$(ctest --test-dir "$build" -N -R '[Ss]lmp' | sed -n 's/^Total Tests: //p')"
((${slmp_tests:-0} > 0)) || fail "no SLMP tests in $build (configure with GATEWAY_BUILD_TESTS=ON)"
ctest --test-dir "$build" -N -R 'SlmpGatewayEndToEnd' | grep -q 'Total Tests: [1-9]' ||
    fail "the SLMP end-to-end tests are not registered in $build"
ok "$slmp_tests SLMP tests registered"

# ---- 2. CTest ----------------------------------------------------------------------------------

step "2/4 SLMP unit, component and process-level tests (CTest)"
IEG_MOSQUITTO="$mosquitto" IEG_SIMULATOR_PYTHON="$python" IEG_REQUIRE_INTEGRATION=1 \
    ctest --test-dir "$build" -R '[Ss]lmp' --output-on-failure --timeout 120 \
    >"$work/ctest.log" 2>&1 || {
    tail -n 60 "$work/ctest.log" >&2
    fail "CTest reported failures"
}
grep -E '% tests passed' "$work/ctest.log" | sed 's/^/  /'
! grep -q '(Skipped)' "$work/ctest.log" || fail "some SLMP tests were skipped"
ok "$slmp_tests SLMP tests passed, none skipped"

# ---- 3. Simulator tests ------------------------------------------------------------------------

step "3/4 SLMP simulator tests (pytest)"
"$python" -c 'import pytest, pytest_asyncio' 2>/dev/null ||
    fail "pytest/pytest-asyncio missing for $python (pip install -e 'slmp-simulator[dev]')"
(cd "$repo/slmp-simulator" && PYTHONPATH="$repo/slmp-simulator/src" "$python" -m pytest -q \
    -p no:cacheprovider) >"$work/pytest.log" 2>&1 || {
    tail -n 40 "$work/pytest.log" >&2
    fail "simulator tests failed"
}
ok "$(tail -n 1 "$work/pytest.log")"

# ---- 4. Black box: gateway + Mosquitto + simulator ---------------------------------------------

step "4/4 black box: gateway executable + Mosquitto + SLMP simulator (example configuration)"
mqtt_port="$(free_port)"
plc_port="$(free_port)"
printf 'listener %s 127.0.0.1\nallow_anonymous true\npersistence false\nlog_dest none\n' \
    "$mqtt_port" >"$work/mosquitto.conf"
"$mosquitto" -c "$work/mosquitto.conf" >/dev/null 2>&1 &
pids+=("$!")
for _ in $(seq 1 100); do
    "$mosquitto_pub" -h 127.0.0.1 -p "$mqtt_port" -t slmp-test/probe -m up 2>/dev/null && break
    sleep 0.1
done
ok "Mosquitto on 127.0.0.1:$mqtt_port"

simulator_healthy "$plc_port" 2>/dev/null && fail "health check passed although nothing listens"
start_simulator "$plc_port" simulator-1.log
ok "simulator on 127.0.0.1:$plc_port; health check (container HEALTHCHECK command) passes"

# The shipped example with only the endpoints rewritten (Compose service names -> loopback).
sed -e "s/host: \"mosquitto\"/host: \"127.0.0.1\"/" -e "s/^  port: 1883$/  port: $mqtt_port/" \
    -e "s/host: \"slmp-simulator\"/host: \"127.0.0.1\"/" \
    -e "s/^      port: 5000 /      port: $plc_port /" \
    "$repo/configs/gateway.slmp.example.yaml" >"$work/gateway.yaml"
if [[ "$(grep -c '127.0.0.1' "$work/gateway.yaml")" != 2 ]] ||
    ! grep -q "port: $mqtt_port" "$work/gateway.yaml" ||
    ! grep -q "port: $plc_port " "$work/gateway.yaml"; then
    fail "could not rewrite the endpoints of configs/gateway.slmp.example.yaml"
fi
ok "configuration: configs/gateway.slmp.example.yaml with loopback endpoints"

start_subscriber "$work/messages.txt"
"$gateway" "$work/gateway.yaml" >"$work/gateway.log" 2>&1 &
gateway_pid=$!
pids+=("$gateway_pid")

deadline=$((SECONDS + TOPIC_TIMEOUT_S))
until "$python" "$validator" validate <"$work/messages.txt" >"$work/validation.txt"; do
    kill -0 "$gateway_pid" 2>/dev/null || fail "gateway exited: $(tail -n 20 "$work/gateway.log")"
    if ((SECONDS >= deadline)); then
        cat "$work/validation.txt"
        fail "not all topics arrived with valid payloads within ${TOPIC_TIMEOUT_S}s"
    fi
    sleep 1
done
sleep 3 # several more poll cycles, all validated again below
"$python" "$validator" validate <"$work/messages.txt" | tee "$work/validation.txt" ||
    fail "payload validation failed"
ok "all 9 topics, every payload valid (metadata, protocol slmp_tcp, GOOD, values per register map)"

require_log "$work/gateway.log" \
    'event=started sources=1 ' \
    "event=source_started source_id=line2-fx5u protocol=slmp_tcp target=127.0.0.1:$plc_port items=9" \
    'component=slmp_tcp source_id=line2-fx5u .*state=Connected' \
    'component=mqtt .*state=Connected'
! grep -Eq 'state=Disconnected|event=no_value_updates|Z (error|critical) \[' "$work/gateway.log" ||
    fail "gateway log reports failures"
ok "gateway log: source started, SLMP and MQTT connected, no failure"

# PLC restart: a clean stop of the simulator (SIGTERM), then a new process on the same port.
kill -TERM "$simulator_pid"
wait "$simulator_pid" && simulator_status=0 || simulator_status=$?
((simulator_status == 0)) || fail "simulator exit code $simulator_status on SIGTERM"
grep -q '"event": "stopped"' "$work/simulator-1.log" || fail "simulator logged no clean stop"
ok "simulator stopped cleanly on SIGTERM (exit code 0)"
deadline=$((SECONDS + 10))
until grep -Eq 'component=slmp_tcp .*state=Disconnected' "$work/gateway.log"; do
    ((SECONDS < deadline)) || fail "gateway did not report the lost PLC"
    sleep 0.2
done
ok "gateway reported the PLC as Disconnected"
sleep 2
kill -0 "$gateway_pid" 2>/dev/null || fail "gateway exited while the PLC was down"
since="$(utc_now)"
start_simulator "$plc_port" simulator-2.log
deadline=$((SECONDS + RECOVERY_TIMEOUT_S))
until "$python" "$validator" fresh "$since" state temperature bottle_count fill_volume running \
    alarm line_speed_delta nozzle_pressure heartbeat <"$work/messages.txt" >"$work/fresh.txt"; do
    ((SECONDS < deadline)) || fail "no fresh telemetry within ${RECOVERY_TIMEOUT_S}s: $(cat "$work/fresh.txt")"
    sleep 1
done
cat "$work/fresh.txt"
kill -0 "$gateway_pid" 2>/dev/null || fail "gateway process changed"
"$python" "$validator" validate <"$work/messages.txt" >/dev/null || fail "payload validation failed after the restart"
ok "same gateway process reconnected; fresh, valid telemetry on all 9 topics"

# Shutdown.
kill -TERM "$gateway_pid"
start=$SECONDS
gateway_status=""
while ((SECONDS - start < STOP_GRACE_S)); do
    if ! kill -0 "$gateway_pid" 2>/dev/null; then
        wait "$gateway_pid" && gateway_status=0 || gateway_status=$?
        break
    fi
    sleep 0.1
done
[[ -n "$gateway_status" ]] || fail "gateway did not stop within ${STOP_GRACE_S}s"
((gateway_status == 0)) || fail "gateway exit code $gateway_status on SIGTERM"
require_log "$work/gateway.log" 'event=shutdown_requested signal=SIGTERM' 'event=stopped '
ok "gateway stopped on SIGTERM with exit code 0 after $((SECONDS - start))s"
stop_subscriber

echo ""
echo "================================================================="
echo "PASS: SLMP integration test ($checks checks in 4 stages passed)"
echo "================================================================="
