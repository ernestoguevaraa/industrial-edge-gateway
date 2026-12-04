#!/usr/bin/env bash
# Standalone build and test of the read-only Mitsubishi SLMP module (docs/MVP5_SLMP_DESIGN.md).
#
#   scripts/slmp/standalone-check.sh [--offline] [--sanitizers] [build-dir]
#
# 1. Direct g++ compilation with exactly -std=c++20 -Wall -Wextra -Wpedantic -Werror (no CMake),
#    then runs every test executable.
# 2. CMake standalone project (standalone/slmp): configure, build, CTest. Verifies that no
#    FetchContent ran (no _deps directory, no FETCHCONTENT cache entries).
# 3. Checks that the test executables link nothing but the C/C++ runtime (no SLMP library).
# 4. --sanitizers: the CMake build and CTest again with ASan+UBSan and with TSan.
#
# --offline re-executes the whole script in a network namespace that has only loopback
# (scripts/fins/offline-exec.sh, which is protocol-neutral), proving that no download is needed.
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
build_dir="${build_dir:-$repo/build-slmp}"

if [ "$offline" = 1 ] && [ "${IEG_SLMP_OFFLINE_CHILD:-0}" != 1 ]; then
    args=()
    [ "$sanitizers" = 1 ] && args+=(--sanitizers)
    args+=("$build_dir")
    exec env IEG_SLMP_OFFLINE_CHILD=1 bash "$repo/scripts/fins/offline-exec.sh" bash "$0" "${args[@]}"
fi

step() { printf '\n== %s\n' "$*"; }
cxx="${CXX:-g++}"

step "environment"
printf 'compiler: '; "$cxx" --version | head -n 1
cmake --version | head -n 1

step "1. direct g++ build: -std=c++20 -Wall -Wextra -Wpedantic -Werror (no CMake)"
direct="$build_dir/direct"
mkdir -p "$direct"
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -pthread -I"$repo/gateway/include"
       -I"$repo/gateway/src" -I"$repo/gateway/tests")
sources=("$repo/gateway/src/slmp/slmp_frame.cpp" "$repo/gateway/src/slmp/slmp_client.cpp"
         "$repo/gateway/src/slmp/slmp_tcp_client.cpp" "$repo/gateway/src/slmp/register_decoder.cpp"
         "$repo/gateway/src/slmp/retry_policy.cpp" "$repo/gateway/src/slmp/d_read_plan.cpp"
         "$repo/gateway/src/slmp/mitsubishi_slmp_source.cpp")
for test in slmp_frame_test slmp_tcp_client_test register_decoder_test retry_policy_test \
            d_read_plan_test mitsubishi_slmp_source_test; do
    "$cxx" "${flags[@]}" "${sources[@]}" "$repo/gateway/tests/slmp/$test.cpp" -o "$direct/$test"
    "$direct/$test" | tail -n 1
done

step "2. CMake standalone project (standalone/slmp)"
cmake -S "$repo/standalone/slmp" -B "$build_dir" -DCMAKE_BUILD_TYPE=Debug > "$build_dir.configure.log"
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
for exe in "$build_dir"/slmp_*_tests; do
    libs="$(ldd "$exe" | awk '{print $1}' | tr '\n' ' ')"
    echo "$(basename "$exe"): $libs"
    if ldd "$exe" | awk '{print $1}' | grep -vqE '^(linux-vdso\.so\.1|libstdc\+\+\.so\.6|libm\.so\.6|libgcc_s\.so\.1|libc\.so\.6|/lib64/ld-linux-x86-64\.so\.2)$'; then
        echo "FAIL: unexpected shared library" >&2
        exit 1
    fi
done

if [ "$sanitizers" = 1 ]; then
    step "4a. ASan + UBSan"
    cmake -S "$repo/standalone/slmp" -B "$build_dir-asan" \
        -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer" > /dev/null
    cmake --build "$build_dir-asan" --parallel > /dev/null
    ctest --test-dir "$build_dir-asan" --output-on-failure | grep -E "tests passed|tests failed"
    step "4b. TSan (setarch -R: GCC 13 TSan needs fixed mmap layout on some kernels)"
    cmake -S "$repo/standalone/slmp" -B "$build_dir-tsan" -DCMAKE_CXX_FLAGS="-fsanitize=thread" > /dev/null
    cmake --build "$build_dir-tsan" --parallel > /dev/null
    setarch "$(uname -m)" -R ctest --test-dir "$build_dir-tsan" --output-on-failure | grep -E "tests passed|tests failed"
fi

step "SLMP standalone check: PASSED"
