#!/usr/bin/env bash
# Fails unless the dependencies of the mandatory C++ integration tests are usable, so CI cannot
# pass with those tests skipped:
#   IEG_MOSQUITTO            executable Mosquitto broker binary
#   IEG_SIMULATOR_PYTHON     Python interpreter with the OPC UA simulator's requirements (asyncua)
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

if [[ "${IEG_REQUIRE_INTEGRATION:-}" != "1" ]]; then
    error "IEG_REQUIRE_INTEGRATION must be 1 (integration tests would skip instead of failing)"
else
    echo "ok: IEG_REQUIRE_INTEGRATION=1"
fi

exit "$failed"
