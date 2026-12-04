#!/usr/bin/env bash
# Fails unless the dependencies of the mandatory C++ integration tests are usable, so CI cannot
# pass with those tests skipped:
#   IEG_MOSQUITTO            executable Mosquitto broker binary
#   IEG_SIMULATOR_PYTHON     Python interpreter with the OPC UA simulator's requirements (asyncua)
#   mosquitto_sub, mosquitto_pub (or IEG_MOSQUITTO_SUB / IEG_MOSQUITTO_PUB) and Python >= 3.12
#                            (IEG_PYTHON, default python3): the FINS/UDP process-level test
#                            (scripts/fins/process-integration-test.sh)
#   IEG_REQUIRE_INTEGRATION  must be 1: the tests then fail instead of skipping (CTest lists a
#                            GTEST_SKIP as "Skipped" but still reports success and exits 0)
# Run by CI before the build. Local development does not need it; without IEG_REQUIRE_INTEGRATION
# the integration tests still skip when a dependency is missing.
set -uo pipefail

failed=0
error() {
    echo "error: $*" >&2
    failed=1
}

if [[ -z "${IEG_MOSQUITTO:-}" ]]; then
    error "IEG_MOSQUITTO is not set"
elif [[ ! -x "$IEG_MOSQUITTO" ]]; then
    error "IEG_MOSQUITTO=$IEG_MOSQUITTO is not an executable file"
else
    echo "ok: IEG_MOSQUITTO=$IEG_MOSQUITTO"
fi

if [[ -z "${IEG_SIMULATOR_PYTHON:-}" ]]; then
    error "IEG_SIMULATOR_PYTHON is not set"
elif ! "$IEG_SIMULATOR_PYTHON" -c 'import asyncua' >/dev/null 2>&1; then
    error "IEG_SIMULATOR_PYTHON=$IEG_SIMULATOR_PYTHON cannot import asyncua (simulator requirements)"
else
    echo "ok: IEG_SIMULATOR_PYTHON=$IEG_SIMULATOR_PYTHON"
fi

for client in sub pub; do
    variable="IEG_MOSQUITTO_${client^^}"
    path="${!variable:-$(command -v "mosquitto_$client" || true)}"
    if [[ -z "$path" || ! -x "$path" ]]; then
        error "mosquitto_$client not found (install mosquitto-clients or set $variable)"
    else
        echo "ok: mosquitto_$client=$path"
    fi
done

if ! "${IEG_PYTHON:-python3}" -c 'import sys; sys.exit(sys.version_info < (3, 12))' >/dev/null 2>&1; then
    error "${IEG_PYTHON:-python3} is not Python >= 3.12 (FINS simulator; set IEG_PYTHON)"
else
    echo "ok: ${IEG_PYTHON:-python3} is Python >= 3.12"
fi

if [[ "${IEG_REQUIRE_INTEGRATION:-}" != "1" ]]; then
    error "IEG_REQUIRE_INTEGRATION must be 1 (integration tests would skip instead of failing)"
else
    echo "ok: IEG_REQUIRE_INTEGRATION=1"
fi

exit "$failed"
