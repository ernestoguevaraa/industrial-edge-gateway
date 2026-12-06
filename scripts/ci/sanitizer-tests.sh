#!/usr/bin/env bash
# Builds the gateway with a sanitizer and runs the complete CTest suite, including the integration
# tests with their real dependencies (Mosquitto, the OPC UA simulator). Used by the CI job
# "sanitizers" and, unchanged, for local reproduction.
#
#   scripts/ci/sanitizer-tests.sh asan|tsan [build-dir] [extra ctest arguments...]
#
#   asan  AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer. Any report fails the
#         test that triggered it (also in the gateway processes the end-to-end tests start).
#   tsan  ThreadSanitizer, with scripts/ci/tsan-suppressions.txt (third-party reports only, each
#         one documented there). Run with address randomization disabled (setarch -R): GCC 13's
#         TSan aborts with "unexpected memory mapping" on kernels that use 32 bits of mmap
#         randomization (Ubuntu 24.04 kernels, WSL 2).
#
# Requires IEG_MOSQUITTO, IEG_SIMULATOR_PYTHON and IEG_REQUIRE_INTEGRATION=1, checked first
# (scripts/ci/check-integration-prereqs.sh), so the integration tests can never be skipped.
# Every test gets CTEST_TIMEOUT seconds (default 120: about six times the slowest test, 18.6 s,
# under either sanitizer) unless it sets its own TIMEOUT property (fins_process_integration: 300 s);
# CTest kills the whole process tree of a test that times out.
set -euo pipefail

mode="${1:?usage: sanitizer-tests.sh asan|tsan [build-dir] [ctest arguments...]}"
build="${2:-build-$mode}"
shift $(($# >= 2 ? 2 : 1))
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$repo"

run=()
case "$mode" in
asan)
    flags="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
    export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:detect_stack_use_after_return=1"
    export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
    ;;
tsan)
    flags="-fsanitize=thread -fno-omit-frame-pointer"
    export TSAN_OPTIONS="suppressions=$repo/scripts/ci/tsan-suppressions.txt:halt_on_error=1:second_deadlock_stack=1"
    run=(setarch "$(uname -m)" -R)
    ;;
*)
    echo "error: unknown sanitizer '$mode' (asan or tsan)" >&2
    exit 2
    ;;
esac

scripts/ci/check-integration-prereqs.sh

cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DGATEWAY_WARNINGS_AS_ERRORS=ON \
    "-DCMAKE_C_FLAGS=$flags" "-DCMAKE_CXX_FLAGS=$flags" "-DCMAKE_EXE_LINKER_FLAGS=$flags"
# The build runs the test executables too (test discovery), so it needs the same environment.
"${run[@]}" cmake --build "$build" --parallel
"${run[@]}" ctest --test-dir "$build" --output-on-failure --timeout "${CTEST_TIMEOUT:-120}" "$@"
