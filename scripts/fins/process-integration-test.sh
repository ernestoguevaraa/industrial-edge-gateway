#!/usr/bin/env bash
# Process-level integration test of the read-only FINS/UDP acquisition: the real gateway
# executable polls the FINS/UDP PLC simulator (fins-simulator/, a separate Python process) and
# publishes to a real Mosquitto broker; a mosquitto_sub process captures what subscribers see.
# Everything runs on 127.0.0.1 with free ports, so it needs neither Docker nor root.
#
# Usage: scripts/fins/process-integration-test.sh [GATEWAY_BINARY]
#
#   GATEWAY_BINARY / IEG_GATEWAY_BINARY  gateway executable (default: build/gateway/gateway)
#   IEG_MOSQUITTO                        mosquitto broker (default: mosquitto on PATH or /usr/sbin)
#   IEG_MOSQUITTO_SUB, IEG_MOSQUITTO_PUB clients (default: on PATH; Ubuntu: mosquitto-clients)
#   IEG_PYTHON                           Python >= 3.12 (default: python3)
#   CC                                   C compiler for the test resolver (default: cc)
#   IEG_REQUIRE_INTEGRATION=1            a missing prerequisite fails (exit 1) instead of
#                                        skipping (exit 77, the CTest skip code)
#   IEG_FINS_TEST_ARTIFACTS=DIR          copy all logs and captures to DIR when finished
#
# The gateway uses configs/gateway.fins.demo.yaml (endpoints, timing and FINS addresses adjusted),
# so the shipped demo point map is what is tested. Verified, in one gateway process unless noted:
#   1. the 10 points arrive with the documented values, JSON types and metadata, and the points
#      of every read are mutually consistent (word orders, signs, scales, bits); the uint32
#      low-word-first counter is seen crossing 65535 -> 65536;
#   2. FINS end code 0x1103 on the second read block (scenario reloaded with SIGHUP): exactly
#      that block's points stop, are counted with last_status 0x00001103, the source stays
#      Connected; back to normal after reloading the no-fault scenario;
#   3. a NaN float32 (memory override): only that point stops, decode_non_finite_value;
#   4. malformed responses (truncated, trailing bytes): malformed_response, still Connected;
#   5. each kind of unattributable response (wrong SID, route, command echo, ICF, sender) is
#      discarded with its own reason, the read times out (Disconnected), then recovers;
#   6. one lost response, one response later than the timeout, and duplicated responses are
#      absorbed by the immediate retry / drained: no failed point, no disconnection; every retry
#      carries a new SID;
#   7. a silent PLC (simulator SIGSTOP) -> Disconnected; SIGCONT -> Connected and fresh data (the
#      backlog of late answers is discarded); a PLC restart (new simulator process) -> recovery;
#   8. over the whole run: every published payload is valid and consistent, the gateway only ever
#      sent Memory Area Read (01 01) requests for the two planned blocks (D29001+8, D29010+4)
#      with consecutive SIDs, and it stops on SIGTERM with exit code 0;
#   9. (second gateway process) a PLC that answers to a fixed UDP port works with local_port set
#      to that port and times out with an ephemeral local port;
#  10. (third gateway process) a wrong PLC node number is never answered and nothing is published;
#  11. (fourth gateway process) the PLC's host name moves to another address while the gateway
#      runs: after the unanswered cycles the gateway reopens its socket, resolves the name again
#      and polls the new address. The name is resolved through scripts/fins/hosts_override.c, a
#      test-only LD_PRELOAD library (no root, no namespaces), so this runs everywhere.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
readonly REPO
readonly SKIP=77
readonly LOG_TIMEOUT_S=25 # the gateway logs its telemetry summary every 10 s
readonly DATA_TIMEOUT_S=15
readonly STOP_TIMEOUT_S=15
readonly SOURCE_ID=press03-cj2
readonly BLOCK1=(state pressure production_count cycle_time ram_position)
readonly BLOCK2=(running door_closed alarm heartbeat motor_power)

gateway="${1:-${IEG_GATEWAY_BINARY:-$REPO/build/gateway/gateway}}"
python="${IEG_PYTHON:-python3}"
mosquitto="${IEG_MOSQUITTO:-$(command -v mosquitto || echo /usr/sbin/mosquitto)}"
mosquitto_sub="${IEG_MOSQUITTO_SUB:-$(command -v mosquitto_sub || true)}"
mosquitto_pub="${IEG_MOSQUITTO_PUB:-$(command -v mosquitto_pub || true)}"

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

missing() {
    if [[ "${IEG_REQUIRE_INTEGRATION:-}" == 1 ]]; then
        fail "missing prerequisite: $*"
    fi
    echo "SKIP: missing prerequisite: $* (set IEG_REQUIRE_INTEGRATION=1 to fail instead)"
    exit "$SKIP"
}

[[ -x "$gateway" ]] || missing "gateway executable '$gateway' (build it or pass its path)"
[[ -x "$mosquitto" ]] || missing "mosquitto broker (IEG_MOSQUITTO)"
[[ -n "$mosquitto_sub" && -x "$mosquitto_sub" ]] || missing "mosquitto_sub (IEG_MOSQUITTO_SUB)"
[[ -n "$mosquitto_pub" && -x "$mosquitto_pub" ]] || missing "mosquitto_pub (IEG_MOSQUITTO_PUB)"
"$python" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null ||
    missing "Python >= 3.12 (IEG_PYTHON)"
cc="${CC:-cc}"
command -v "$cc" >/dev/null || missing "C compiler '$cc' for the test resolver (CC)"

work="$(mktemp -d)"
# Test-only resolver for phase 11 (scripts/fins/hosts_override.c).
"$cc" -shared -fPIC -O2 -Wall -Wextra -Werror -o "$work/hosts_override.so" \
    "$REPO/scripts/fins/hosts_override.c" -ldl ||
    { rm -rf "$work"; fail "cannot build scripts/fins/hosts_override.c with $cc"; }
declare -A pids=()
phase="setup"

stop_process() { # name [signal]: stops a started process (continuing it first if stopped)
    local name="$1" signal="${2:-TERM}" pid="${pids[$1]:-}"
    [[ -n "$pid" ]] || return 0
    kill -CONT "$pid" 2>/dev/null || true
    kill "-$signal" "$pid" 2>/dev/null || true
    local deadline=$((SECONDS + STOP_TIMEOUT_S))
    while kill -0 "$pid" 2>/dev/null && ((SECONDS < deadline)); do sleep 0.1; done
    kill -KILL "$pid" 2>/dev/null || true
    local status=0
    wait "$pid" 2>/dev/null || status=$?
    unset "pids[$name]"
    return "$status"
}

cleanup() {
    local status=$?
    local name
    for name in "${!pids[@]}"; do stop_process "$name" TERM || true; done
    if ((status != 0 && status != SKIP)); then
        echo "---- diagnostics (failed in phase: $phase; work dir $work) ----" >&2
        for file in "$work"/*.log; do
            [[ -f "$file" ]] || continue
            echo "---- tail of $(basename "$file")" >&2
            tail -n 25 "$file" >&2
        done
    fi
    if [[ -n "${IEG_FINS_TEST_ARTIFACTS:-}" ]]; then
        mkdir -p "$IEG_FINS_TEST_ARTIFACTS" && cp -r "$work"/. "$IEG_FINS_TEST_ARTIFACTS"/
    fi
    rm -rf "$work"
    exit "$status"
}
trap cleanup EXIT

check() { "$python" "$REPO/scripts/fins/telemetry_check.py" "$@"; }

free_port() { # tcp|udp
    "$python" -c '
import socket, sys
kind = socket.SOCK_STREAM if sys.argv[1] == "tcp" else socket.SOCK_DGRAM
with socket.socket(socket.AF_INET, kind) as s:
    s.bind(("127.0.0.1", 0))
    print(s.getsockname()[1])' "$1"
}

lines() { wc -l <"$1" | tr -d ' '; }

# wait_for_log FILE AFTER_LINE REGEX [TIMEOUT_S]: waits until a line after AFTER_LINE matches.
wait_for_log() {
    local file="$1" after="$2" pattern="$3" timeout="${4:-$LOG_TIMEOUT_S}"
    local deadline=$((SECONDS + timeout))
    until tail -n "+$((after + 1))" "$file" | grep -Eq -- "$pattern"; do
        ((SECONDS < deadline)) || fail "$(basename "$file") lacks '$pattern' within ${timeout}s"
        sleep 0.2
    done
}

# log_lacks FILE AFTER_LINE REGEX MESSAGE: fails if a line after AFTER_LINE matches.
log_lacks() {
    local file="$1" after="$2" pattern="$3" message="$4" found
    found="$(tail -n "+$((after + 1))" "$file" | grep -E -m 1 -- "$pattern" || true)"
    [[ -z "$found" ]] || fail "$message: $found"
}

# wait_for_data AFTER_LINE TAG...: waits until every tag has a message after AFTER_LINE.
wait_for_data() {
    local after="$1"
    shift
    local deadline=$((SECONDS + DATA_TIMEOUT_S))
    until check fresh --after-line "$after" "$@" <"$work/capture.txt" >"$work/check.out"; do
        ((SECONDS < deadline)) || fail "no fresh telemetry within ${DATA_TIMEOUT_S}s: $(cat "$work/check.out")"
        sleep 0.2
    done
}

# ---- Processes ----------------------------------------------------------------------------------

mqtt_port="$(free_port tcp)"
sim_port="$(free_port udp)"

start_broker() {
    cat >"$work/mosquitto.conf" <<EOF
listener $mqtt_port 127.0.0.1
allow_anonymous true
persistence false
EOF
    "$mosquitto" -c "$work/mosquitto.conf" >"$work/mosquitto.log" 2>&1 &
    pids[broker]=$!
}

# Subscribes to industrial/# and returns once a probe message came back through the broker.
start_subscriber() {
    : >"$work/capture.txt"
    local attempt
    for attempt in $(seq 1 100); do
        if [[ -z "${pids[subscriber]:-}" ]] || ! kill -0 "${pids[subscriber]}" 2>/dev/null; then
            "$mosquitto_sub" -h 127.0.0.1 -p "$mqtt_port" -t 'industrial/#' -t 'probe/fins' -v \
                >>"$work/capture.txt" 2>>"$work/subscriber.log" &
            pids[subscriber]=$!
        fi
        "$mosquitto_pub" -h 127.0.0.1 -p "$mqtt_port" -t probe/fins -m "ready $attempt" \
            >/dev/null 2>&1 || true
        grep -q '^probe/fins ' "$work/capture.txt" && return 0
        sleep 0.1
    done
    fail "the broker or subscriber did not become ready"
}

# start_simulator LOG [RESPONSE_PORT] [ADDRESS]: the simulator on ADDRESS (default 127.0.0.1)
# and sim_port with the active scenario file, answering to RESPONSE_PORT if given (0 = the
# request's port); returns once it answers a read.
start_simulator() {
    local log="$1" response_port="${2:-0}" address="${3:-127.0.0.1}"
    PYTHONPATH="$REPO/fins-simulator/src" PYTHONUNBUFFERED=1 "$python" -m fins_simulator \
        --host "$address" --port "$sim_port" --tick-ms 250 --summary-s 0 --log-level DEBUG \
        --log-format json --scenario "$work/scenario.json" --response-port "$response_port" \
        >"$work/$log" 2>&1 &
    pids[simulator]=$!
    local deadline=$((SECONDS + 15))
    until PYTHONPATH="$REPO/fins-simulator/src" "$python" -m fins_simulator.client \
        --host "$address" --port "$sim_port" --local-port "$response_port" --gateway-node 254 \
        --timeout-s 0.2 0 >/dev/null 2>&1; do
        kill -0 "${pids[simulator]}" 2>/dev/null || fail "the simulator exited: $(tail -n 5 "$work/$log")"
        ((SECONDS < deadline)) || fail "the simulator did not answer"
    done
}

# write_config NAME [KEY=VALUE...]: configs/gateway.fins.demo.yaml for this test, with host,
# local_port and plc_node overridable. Every substitution must match exactly once.
write_config() {
    local name="$1"
    shift
    "$python" - "$REPO/configs/gateway.fins.demo.yaml" "$work/$name" "$mqtt_port" "$sim_port" \
        "$@" <<'EOF'
import re, sys
source, target, mqtt_port, sim_port, *overrides = sys.argv[1:]
options = dict(item.split("=", 1) for item in overrides)
text = open(source, encoding="utf-8").read()
substitutions = [
    (r'(?m)^(  host: )"mosquitto"', r'\g<1>"127.0.0.1"'),
    (r"(?m)^(  port: )1883$", rf"\g<1>{mqtt_port}"),
    (r'(?m)^(  client_id: )"[^"]*"', r'\g<1>"ieg-fins-process-test"'),
    (r'(?m)^(      host: )"fins-simulator"', rf'\g<1>"{options.get("host", "127.0.0.1")}"'),
    (r"(?m)^(      port: )9600$", rf"\g<1>{sim_port}"),
    (r"(?m)^(      local_port: )0\b", rf"\g<1>{options.get('local_port', '0')}"),
    (r"(?m)^(      plc:\n        node: )10\b", rf"\g<1>{options.get('plc_node', '10')}"),
    (r"(?m)^(      poll_interval_ms: )1000\b", r"\g<1>500"),
    (r"(?m)^(      timeout_ms: )500\b", r"\g<1>250"),
    (r"(?m)^(        retry_delay_ms: )100\b", r"\g<1>50"),
]
for pattern, replacement in substitutions:
    text, count = re.subn(pattern, replacement, text)
    if count != 1:
        sys.exit(f"configs/gateway.fins.demo.yaml: {pattern!r} matched {count} times")
open(target, "w", encoding="utf-8").write(text)
EOF
}

start_gateway() { # CONFIG LOG
    # debug: the telemetry summary is logged every 10 s even when nothing was lost.
    IEG_LOG_LEVEL=debug "$gateway" "$work/$1" >"$work/$2" 2>&1 &
    pids[gateway]=$!
}

# The gateway resolving host names through "$work/hosts" first (scripts/fins/hosts_override.c,
# read on every lookup): rewriting the file moves a name to another address for the running
# gateway. Under ASan, a preloaded library precedes the ASan runtime in the library list, which
# only this process is told to accept.
start_gateway_with_hosts() { # CONFIG LOG
    IEG_LOG_LEVEL=debug LD_PRELOAD="$work/hosts_override.so" IEG_TEST_HOSTS="$work/hosts" \
        ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}verify_asan_link_order=0" \
        "$gateway" "$work/$1" >"$work/$2" 2>&1 &
    pids[gateway]=$!
}

# wait_for_summary LOG: returns after the gateway's next telemetry summary (and the per-point
# no_value_updates lines logged with it), i.e. everything until now has been reported.
wait_for_summary() {
    wait_for_log "$work/$1" "$(lines "$work/$1")" 'event=telemetry_summary ' 15
    sleep 0.2
}

stop_gateway() { # LOG: SIGTERM, exit code 0, clean stop logged
    local log="$1" start=$SECONDS status=0
    stop_process gateway TERM || status=$?
    ((status == 0)) || fail "gateway exit code $status after SIGTERM"
    ((SECONDS - start < STOP_TIMEOUT_S)) || fail "gateway took $((SECONDS - start))s to stop"
    grep -q 'event=shutdown_requested signal=SIGTERM' "$work/$log" || fail "no shutdown_requested in $log"
    grep -q '\[runtime\] event=stopped ' "$work/$log" || fail "no clean stop in $log"
}

# load_scenario JSON: makes JSON the active scenario (SIGHUP) and waits until it is loaded.
load_scenario() {
    local mark
    mark="$(lines "$work/simulator.log")"
    printf '%s\n' "$1" >"$work/scenario.json"
    kill -HUP "${pids[simulator]}"
    wait_for_log "$work/simulator.log" "$mark" '"event": "scenario_loaded"' 5
}

load_scenario_file() { load_scenario "$(cat "$REPO/fins-simulator/scenarios/$1")"; }

# ---- Analysis of the simulator's request log ----------------------------------------------------

# requests_check LOG...: every request from the gateway (FINS node 0.20.0) was 01 01 for a
# planned block, with consecutive SIDs per log; nothing was rejected or ignored.
requests_check() {
    "$python" - "$@" <<'EOF'
import json, sys
planned = {(29001, 8), (29010, 4)}
total = 0
for path in sys.argv[1:]:
    previous = None
    for number, line in enumerate(open(path, encoding="utf-8"), start=1):
        if not line.startswith("{"):
            continue
        event = json.loads(line)
        if event["event"] in ("command_rejected", "request_ignored"):
            sys.exit(f"{path}:{number}: {event['event']}: {line.strip()}")
        if event["event"] != "request" or event["source"] != "0.20.0":
            continue  # the readiness probe uses the health check node (254)
        total += 1
        if event["command"] != "0x0101" or (event["start"], event["count"]) not in planned:
            sys.exit(f"{path}:{number}: unexpected request {line.strip()}")
        sid = event["sid"]
        if previous is not None and sid != previous % 255 + 1:
            sys.exit(f"{path}:{number}: SID {sid} after {previous} (expected {previous % 255 + 1})")
        previous = sid
print(f"  {total} requests, all Memory Area Read of D29001+8 or D29010+4, SIDs consecutive")
EOF
}

# retried_after_fault LOG AFTER_LINE RULE: the request after RULE's first application is a retry
# of the same block with the next SID.
retried_after_fault() {
    "$python" - "$@" <<'EOF'
import json, sys
path, after, rule = sys.argv[1], int(sys.argv[2]), sys.argv[3]
requests = [json.loads(line) for number, line in enumerate(open(path, encoding="utf-8"), 1)
            if number > after and line.startswith("{") and '"event": "request"' in line]
requests = [request for request in requests if request["source"] == "0.20.0"]
for first, second in zip(requests, requests[1:]):
    if first["fault"] == rule:
        same = (first["start"], first["count"]) == (second["start"], second["count"])
        if same and second["sid"] == first["sid"] % 255 + 1 and second["fault"] is None:
            print(f"  SID {first['sid']} ({rule}) retried as SID {second['sid']} for "
                  f"D{first['start']}+{first['count']}")
            sys.exit(0)
        sys.exit(f"no immediate retry after {rule}: {first} then {second}")
sys.exit(f"no request with fault {rule} followed by another request")
EOF
}

# ---- Test ---------------------------------------------------------------------------------------

echo "==> gateway $gateway, mosquitto $mosquitto, python $("$python" --version 2>&1)"
phase="start"
start_broker
start_subscriber
# Frozen at tick 0 until the gateway publishes, so the counter is seen before it passes 65535
# however long the gateway takes to start.
printf '%s\n' '{"description": "frozen until the gateway publishes", "freeze": true}' \
    >"$work/scenario.json"
start_simulator simulator.log
write_config gateway.yaml
start_gateway gateway.yaml gateway.log

phase="1 normal telemetry"
echo "==> 1. normal telemetry: 10 points, values, types, consistency"
wait_for_data 0 "${BLOCK1[@]}" "${BLOCK2[@]}"
load_scenario_file none.json # the model runs from now on
mark="$(lines "$work/capture.txt")"
wait_for_data "$mark" production_count
sleep 3 # the counter starts at 65530 and passes 65535 after 1.5 s (4 ticks/s)
check validate --exact <"$work/capture.txt" || fail "invalid payloads"
check consistency --require-crossing <"$work/capture.txt" || fail "inconsistent values"
for pattern in 'event=started sources=1 ' \
    "event=source_started source_id=$SOURCE_ID protocol=fins_udp target=127.0.0.1:$sim_port items=10" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Connected" 'component=mqtt .*state=Connected'; do
    grep -Eq -- "$pattern" "$work/gateway.log" || fail "gateway log lacks '$pattern'"
done

phase="2 end codes"
echo "==> 2. end code 0x1103 on the second block (SIGHUP reload), then recovery"
gw_mark="$(lines "$work/gateway.log")"
load_scenario_file end-codes.json
for tag in "${BLOCK2[@]}"; do
    wait_for_log "$work/gateway.log" "$gw_mark" \
        "event=no_value_updates source_id=$SOURCE_ID asset=site01\.line01\.press03 tag=$tag .*last_status=0x00001103 diagnostic=\"fins_end_code_0x1103\""
done
quiet="$(lines "$work/capture.txt")" # every block 2 read after this point has failed
sleep 2
check fresh --after-line "$quiet" "${BLOCK1[@]}" <"$work/capture.txt" || fail "block 1 stopped"
check silent --after-line "$quiet" "${BLOCK2[@]}" <"$work/capture.txt" || fail "block 2 published"
log_lacks "$work/gateway.log" "$gw_mark" 'component=fins_udp .*state=Disconnected' \
    "an end code disconnected the source"
log_lacks "$work/gateway.log" "$gw_mark" "event=no_value_updates .* tag=($(IFS='|'; echo "${BLOCK1[*]}")) " \
    "a block 1 point failed"
mark="$(lines "$work/capture.txt")"
load_scenario_file none.json
wait_for_data "$mark" "${BLOCK2[@]}"

phase="3 bad value"
echo "==> 3. NaN in cycle_time: only that point fails (decode_non_finite_value)"
gw_mark="$(lines "$work/gateway.log")"
load_scenario_file bad-values.json
wait_for_log "$work/gateway.log" "$gw_mark" \
    "event=no_value_updates source_id=$SOURCE_ID .* tag=cycle_time .*last_status=none diagnostic=\"decode_non_finite_value\""
quiet="$(lines "$work/capture.txt")"
sleep 2
check silent --after-line "$quiet" cycle_time <"$work/capture.txt" || fail "NaN published"
check fresh --after-line "$quiet" state pressure production_count ram_position "${BLOCK2[@]}" \
    <"$work/capture.txt" || fail "the other points stopped"
mark="$(lines "$work/capture.txt")"
load_scenario_file none.json
wait_for_data "$mark" cycle_time

phase="4 malformed"
echo "==> 4. malformed responses: malformed_response, still Connected"
gw_mark="$(lines "$work/gateway.log")"
mark="$(lines "$work/capture.txt")"
load_scenario_file malformed.json
wait_for_log "$work/gateway.log" "$gw_mark" \
    "event=no_value_updates source_id=$SOURCE_ID .*last_status=none diagnostic=\"malformed_response\""
check fresh --after-line "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}" <"$work/capture.txt" ||
    fail "no read succeeded between the malformed responses"
log_lacks "$work/gateway.log" "$gw_mark" 'component=fins_udp .*state=Disconnected' \
    "a malformed response disconnected the source"
load_scenario_file none.json

phase="5 unattributable"
echo "==> 5. unattributable responses: discarded with their reason, timeout, recovery"
for fault in wrong_sid:sid_mismatch wrong_route:route_mismatch wrong_command:command_mismatch \
    not_response:not_a_response wrong_sender:unexpected_sender; do
    gw_mark="$(lines "$work/gateway.log")"
    load_scenario "{\"faults\": [{\"type\": \"${fault%%:*}\", \"count\": 2}]}"
    wait_for_log "$work/gateway.log" "$gw_mark" \
        "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: no matching response within 250 ms \(SID 0x[0-9A-F]{2}\); discarded [0-9]+ datagram\(s\), last: ${fault#*:}\""
    wait_for_log "$work/gateway.log" "$gw_mark" "component=fins_udp source_id=$SOURCE_ID .*state=Connected"
    echo "    ${fault%%:*}: discarded as ${fault#*:}, Disconnected, Connected again"
done

phase="6 absorbed faults"
echo "==> 6. one lost, one late and duplicated responses: absorbed without failures"
wait_for_summary gateway.log # failures of phase 5 are reported before gw_mark
gw_mark="$(lines "$work/gateway.log")"
sim_mark="$(lines "$work/simulator.log")"
load_scenario '{"faults": [{"name": "lost", "type": "drop", "count": 1}]}'
wait_for_log "$work/simulator.log" "$sim_mark" '"event": "fault_injected".*"rule": "lost"' 5
sleep 1
retried_after_fault "$work/simulator.log" "$sim_mark" lost || fail "the lost read was not retried"
sim_mark="$(lines "$work/simulator.log")"
load_scenario '{"faults": [{"name": "late", "type": "delay", "delay_ms": 400, "count": 1}]}'
wait_for_log "$work/simulator.log" "$sim_mark" '"event": "fault_injected".*"rule": "late"' 5
sleep 1
retried_after_fault "$work/simulator.log" "$sim_mark" late || fail "the late read was not retried"
sim_mark="$(lines "$work/simulator.log")"
load_scenario '{"faults": [{"name": "copies", "type": "duplicate", "copies": 3, "count": 6}]}'
wait_for_log "$work/simulator.log" "$sim_mark" '"event": "fault_injected".*"rule": "copies"' 5
sleep 3
load_scenario_file none.json
wait_for_summary gateway.log # it reports every failed point since the previous summary
log_lacks "$work/gateway.log" "$gw_mark" 'event=no_value_updates' \
    "a point failed although every fault was absorbed"
log_lacks "$work/gateway.log" "$gw_mark" 'component=fins_udp .*state=Disconnected' \
    "an absorbed fault disconnected the source"

phase="7 silent PLC and restart"
echo "==> 7. silent PLC (SIGSTOP) and recovery (SIGCONT)"
gw_mark="$(lines "$work/gateway.log")"
kill -STOP "${pids[simulator]}"
wait_for_log "$work/gateway.log" "$gw_mark" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: no matching response within 250 ms"
sleep 4 # several failed cycles: the source backs off
mark="$(lines "$work/capture.txt")"
kill -CONT "${pids[simulator]}"
wait_for_data "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}"
wait_for_log "$work/gateway.log" "$gw_mark" "component=fins_udp source_id=$SOURCE_ID .*state=Connected"

echo "==> 7. PLC restart (new simulator process on the same port)"
gw_mark="$(lines "$work/gateway.log")"
stop_process simulator TERM || fail "the simulator did not stop cleanly"
grep -q '"event": "stopped"' "$work/simulator.log" || fail "the simulator did not log its stop"
wait_for_log "$work/gateway.log" "$gw_mark" "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected"
mark="$(lines "$work/capture.txt")"
start_simulator simulator-restarted.log
wait_for_data "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}"
wait_for_log "$work/gateway.log" "$gw_mark" "component=fins_udp source_id=$SOURCE_ID .*state=Connected"
sleep 1

phase="8 whole run"
echo "==> 8. whole run: payloads, consistency, requests on the wire, clean stop"
check validate --exact <"$work/capture.txt" || fail "invalid payloads during the run"
check consistency <"$work/capture.txt" || fail "inconsistent values during the run"
requests_check "$work/simulator.log" "$work/simulator-restarted.log" || fail "unexpected requests"
stop_gateway gateway.log
log_lacks "$work/gateway.log" 0 '\] event=(start_failed|config_error|consumer_failed|publish_failed)' \
    "gateway error"

phase="9 fixed response port"
echo "==> 9. PLC answering to a fixed UDP port: local_port set -> works, ephemeral -> timeout"
stop_process simulator TERM || fail "the simulator did not stop cleanly"
response_port="$(free_port udp)"
start_simulator simulator-fixed-port.log "$response_port"
write_config gateway-fixed-port.yaml "local_port=$response_port"
mark="$(lines "$work/capture.txt")"
start_gateway gateway-fixed-port.yaml gateway-fixed-port.log
wait_for_data "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}"
stop_gateway gateway-fixed-port.log
write_config gateway-ephemeral.yaml
start_gateway gateway-ephemeral.yaml gateway-ephemeral.log
wait_for_log "$work/gateway-ephemeral.log" 0 \
    "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: "
mark="$(lines "$work/capture.txt")"
sleep 2
check silent --after-line "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}" <"$work/capture.txt" ||
    fail "telemetry although the answers went to another port"
stop_gateway gateway-ephemeral.log

phase="10 wrong node"
echo "==> 10. wrong PLC node: never answered, nothing published"
stop_process simulator TERM || fail "the simulator did not stop cleanly"
start_simulator simulator-wrong-node.log
write_config gateway-wrong-node.yaml plc_node=11
mark="$(lines "$work/capture.txt")"
start_gateway gateway-wrong-node.yaml gateway-wrong-node.log
wait_for_log "$work/simulator-wrong-node.log" 0 \
    '"event": "request_ignored".*"reason": "destination_mismatch".*"destination": "0.11.0"' 10
wait_for_log "$work/gateway-wrong-node.log" 0 \
    "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: "
sleep 1
check silent --after-line "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}" <"$work/capture.txt" ||
    fail "telemetry from a PLC that was never addressed"
stop_gateway gateway-wrong-node.log
stop_process simulator TERM || fail "the simulator did not stop cleanly"

phase="11 address change"
echo "==> 11. the PLC's host name moves to another address: the gateway resolves it again"
printf '127.0.0.1 fins-plc\n' >"$work/hosts"
start_simulator simulator-address-1.log 0 127.0.0.1
write_config gateway-moving.yaml host=fins-plc
mark="$(lines "$work/capture.txt")"
start_gateway_with_hosts gateway-moving.yaml gateway-moving.log
wait_for_data "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}"
grep -q "target=fins-plc:$sim_port " "$work/gateway-moving.log" ||
    fail "the gateway does not poll the host name fins-plc"
# The PLC moves: the old address goes silent, the name points to the new one.
gw_mark="$(lines "$work/gateway-moving.log")"
stop_process simulator TERM || fail "the simulator did not stop cleanly"
printf '127.0.0.2 fins-plc\n' >"$work/hosts"
start_simulator simulator-address-2.log 0 127.0.0.2
mark="$(lines "$work/capture.txt")"
wait_for_data "$mark" "${BLOCK1[@]}" "${BLOCK2[@]}"
wait_for_log "$work/gateway-moving.log" "$gw_mark" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Disconnected detail=\"timeout: "
wait_for_log "$work/gateway-moving.log" "$gw_mark" \
    "component=fins_udp source_id=$SOURCE_ID .*state=Connected"
grep -q '"event": "request".*"source": "0.20.0"' "$work/simulator-address-2.log" ||
    fail "the gateway never reached the PLC at its new address"
check validate --exact --after-line "$mark" <"$work/capture.txt" ||
    fail "invalid payloads after the address change"
stop_gateway gateway-moving.log
stop_process simulator TERM || fail "the simulator did not stop cleanly"
echo "    polled fins-plc at 127.0.0.1, then at 127.0.0.2 after the name moved"

phase="done"
echo "PASS: FINS/UDP process-level integration test"
