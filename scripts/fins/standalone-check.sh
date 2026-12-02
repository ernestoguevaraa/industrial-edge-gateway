#!/usr/bin/env bash
# Standalone build and test of the read-only Omron FINS/UDP module (docs/MVP4_FINS_DESIGN.md).
#
#   scripts/fins/standalone-check.sh [--offline] [--sanitizers] [build-dir]
#
# 1. Direct g++ compilation with exactly -std=c++20 -Wall -Wextra -Wpedantic -Werror (no CMake),
#    then runs both test executables.
# 2. CMake standalone project (standalone/fins): configure, build, CTest. Verifies that no
#    FetchContent ran (no _deps directory, no FETCHCONTENT cache entries).
# 3. Checks that the test executables link nothing but the C/C++ runtime.
# 4. --sanitizers: the CMake build and CTest again with ASan+UBSan and with TSan.
#
# --offline re-executes the whole script in a network namespace that has only loopback
# (scripts/fins/offline-exec.sh), proving that no download is needed.
# Needs only g++ (C++20), CMake >= 3.25 and a POSIX system; never needs Internet or extra packages.
set -euo pipefail

repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
offline=0
sanitizers=0
build_dir=""
for arg in "$@"; do
    case "$arg" in
    --offline) offline=1 ;;
    --sanitizers) sanitizers=1 ;;
    -*) echo "unknown option: $arg" >&2; exit 2 ;;
    *) build_dir="$arg" ;;
    esac
done
build_dir="${build_dir:-$repo/build-fins}"

if [ "$offline" = 1 ] && [ "${IEG_FINS_OFFLINE_CHILD:-0}" != 1 ]; then
    args=()
    [ "$sanitizers" = 1 ] && args+=(--sanitizers)
    args+=("$build_dir")
    exec env IEG_FINS_OFFLINE_CHILD=1 "$repo/scripts/fins/offline-exec.sh" "$0" "${args[@]}"
fi

step() { printf '\n== %s\n' "$*"; }
cxx="${CXX:-g++}"

step "environment"
printf 'compiler: '; "$cxx" --version | head -n 1
cmake --version | head -n 1
if [ "${IEG_FINS_OFFLINE_CHILD:-0}" = 1 ]; then
    python3 - <<'PY'
import socket
names = [name for _, name in socket.if_nameindex()]
try:
    socket.create_connection(("1.1.1.1", 443), timeout=3).close()
    state = "REACHABLE"
except OSError as error:
    state = f"unreachable ({error.strerror})"
print(f"offline namespace: interfaces={names}, external network {state}")
PY
fi

step "1. direct g++ build: -std=c++20 -Wall -Wextra -Wpedantic -Werror (no CMake)"
direct="$build_dir/direct"
mkdir -p "$direct"
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -pthread -I"$repo/gateway/include"
       -I"$repo/gateway/src" -I"$repo/gateway/tests")
sources=("$repo/gateway/src/fins/fins_frame.cpp" "$repo/gateway/src/fins/fins_client.cpp"
         "$repo/gateway/src/fins/fins_udp_client.cpp" "$repo/gateway/src/fins/dm_decoder.cpp"
         "$repo/gateway/src/fins/retry_policy.cpp" "$repo/gateway/src/fins/dm_read_plan.cpp"
         "$repo/gateway/src/fins/omron_fins_source.cpp")
for test in fins_frame_test fins_udp_client_test dm_decoder_test retry_policy_test \
            dm_read_plan_test omron_fins_source_test; do
    "$cxx" "${flags[@]}" "${sources[@]}" "$repo/gateway/tests/fins/$test.cpp" -o "$direct/$test"
    "$direct/$test" | tail -n 1
done

step "2. CMake standalone project (standalone/fins)"
cmake -S "$repo/standalone/fins" -B "$build_dir" -DCMAKE_BUILD_TYPE=Debug > "$build_dir.configure.log"
tail -n 1 "$build_dir.configure.log"
cmake --build "$build_dir" --parallel > "$build_dir.build.log"
echo "build: OK"
if [ -d "$build_dir/_deps" ] || grep -qi '^FETCHCONTENT' "$build_dir/CMakeCache.txt"; then
    echo "FAIL: FetchContent was triggered" >&2
    exit 1
fi
echo "FetchContent: not used (no _deps directory, no FETCHCONTENT cache entries)"
ctest --test-dir "$build_dir" --output-on-failure

step "3. link dependencies of the test executables"
for exe in "$build_dir"/fins_*_tests; do
    libs="$(ldd "$exe" | awk '{print $1}' | tr '\n' ' ')"
    echo "$(basename "$exe"): $libs"
    if ldd "$exe" | awk '{print $1}' | grep -vqE '^(linux-vdso\.so\.1|libstdc\+\+\.so\.6|libm\.so\.6|libgcc_s\.so\.1|libc\.so\.6|/lib64/ld-linux-x86-64\.so\.2)$'; then
        echo "FAIL: unexpected shared library" >&2
        exit 1
    fi
done

if [ "$sanitizers" = 1 ]; then
    step "4a. ASan + UBSan"
    cmake -S "$repo/standalone/fins" -B "$build_dir-asan" \
        -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer" > /dev/null
    cmake --build "$build_dir-asan" --parallel > /dev/null
    ctest --test-dir "$build_dir-asan" --output-on-failure | grep -E "tests passed|tests failed"
    step "4b. TSan (setarch -R: GCC 13 TSan needs fixed mmap layout on some kernels)"
    cmake -S "$repo/standalone/fins" -B "$build_dir-tsan" -DCMAKE_CXX_FLAGS="-fsanitize=thread" > /dev/null
    cmake --build "$build_dir-tsan" --parallel > /dev/null
    setarch "$(uname -m)" -R ctest --test-dir "$build_dir-tsan" --output-on-failure | grep -E "tests passed|tests failed"
fi

step "FINS standalone check: PASSED"
