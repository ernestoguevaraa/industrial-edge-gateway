# Development environment without root or GitHub access

How to set up a build and test environment for this repository on a machine where you cannot
use `sudo`/`apt install` and cannot download from github.com, for example a sandboxed container
used by an AI coding agent. With root and GitHub access, follow the CI instead
(`.github/workflows/ci.yml`, `docs/RUNBOOK.md` §7–8); nothing here is needed then.

The script below needs Ubuntu 24.04 (the CI image), the preinstalled `gcc`/`g++` 13, `cmake`
(3.25 or later), `python3.12` with `venv`, `git`, `curl` and `xz`, and HTTP access to
`archive.ubuntu.com`, `deb.debian.org` and `pypi.org`. It takes a few minutes and about 750 MB
of disk (each build directory adds roughly 300–450 MB). It changes nothing in the repository and
writes only to `$IEG_DEV` (and possibly pip's cache in `~/.cache`).

## 1. Quick start

```bash
# Already set up (e.g. a later task in the same machine)? Then only:
source ~/ieg-dev/env.sh

# Otherwise: extract the setup script from this document and run it (idempotent).
sed -n '/^# >>> ieg-dev-setup/,/^# <<< ieg-dev-setup/p' docs/DEV_ENVIRONMENT.md > /tmp/ieg-dev-setup.sh
bash /tmp/ieg-dev-setup.sh            # installs into ~/ieg-dev (override with IEG_DEV=/path)
source ~/ieg-dev/env.sh
```

Then build and test as in CI, adding the three `$IEG_CMAKE_ARGS` options (§3).

## 2. What the environment differs in from CI

**System packages** are the exact Ubuntu 24.04 packages CI installs (`ninja-build`,
`libmbedtls-dev`, `libmodbus-dev`, `libsqlite3-dev`, `mosquitto`, `clang-18`, `clang-format-18`,
`clang-tidy-18`). The script downloads them with a user-level apt configuration and unpacks them
with `dpkg -x` into `$IEG_DEV/sysroot` (no root). Small wrapper scripts in `$IEG_DEV/bin` set
`LD_LIBRARY_PATH` for the LLVM tools and mosquitto only.

**Third-party sources.** `cmake/Dependencies.cmake` downloads pinned release archives from
github.com (FetchContent, SHA256-verified). Without GitHub, the closest versions available from
the Debian/Ubuntu archives are used instead. Their downloads are checked against the SHA256
values published in the archives' `Sources` indices (hard-coded below):

| Dependency | Pinned (CI) | Used here | Adjustment |
|---|---|---|---|
| spdlog | 1.15.0 | 1.15.1 (Ubuntu `+ds`) | Debian removed the bundled fmt; restored from fmt 11.1.1 into `include/spdlog/fmt/bundled` |
| yaml-cpp | 0.8.0 | 0.8.0 (Debian `+dfsg`) | none |
| nlohmann/json | 3.11.3 (`json.tar.xz`) | 3.11.3 (GitHub tag archive) | none |
| open62541 | 1.4.21 amalgamation | 1.4.18 amalgamation | generated with upstream's own release recipe (`tools/ci.sh build_release_amalgamation`) from the Debian source; a local `v1.4.18` git tag gives the exact version string |
| paho.mqtt.c | 1.3.16 | 1.3.13 (Ubuntu 24.04) | `const` added to the six `MQTTProperties_*` getter parameters (as in ≥ 1.3.14; the gateway needs it); alias target `eclipse-paho-mqtt-c::paho-mqtt3a-static` |
| googletest | 1.15.2 | 1.16.0 | none |

The generated open62541 1.4.18 amalgamation is reproducible: `open62541.c` SHA256
`26c552c02ae965b6cdac11bcd6bf427fb55dba8a149810cb4afb45a796836333`, `open62541.h`
`550887992016c2d15a935fe05642fa12d5d9d071f3c054e701fc429397736b9d` (identical in two independent
setups).

**Build integration without changing the repository.** The script writes a copy of
`cmake/Dependencies.cmake` to `$IEG_DEV/cmake-override/Dependencies.cmake`, with every `URL` and
`URL_HASH` replaced by a local `SOURCE_DIR`, the open62541 version check set to 1.4.18 and the paho
alias added. `-DCMAKE_MODULE_PATH=$IEG_DEV/cmake-override` makes `include(Dependencies)` find this
copy first, because the project appends its own `cmake/` directory to `CMAKE_MODULE_PATH`.
Everything else in the project's CMake (warnings, mbedTLS, libmodbus and SQLite checks) is used
unchanged. If `cmake/Dependencies.cmake` changes, run the script again: it regenerates the copy and
fails loudly if it cannot.

Consequences:

- A green local run is strong evidence but not proof that the real CI is green: CI uses the
  pinned versions. Say so in reports.
- `MosquittoIntegration.StopDuringBlockedPublishIsStoppedEvenWhenShutdownDiscardWinsTheRace`
  takes about 150 s here (about 2.5 s per iteration for 60 iterations), so the full suite (537
  tests after MVP 3) takes about 5 minutes instead of one or two. It passes. The cause is
  probably paho 1.3.13 (not verified).
- Once, in a full gcc Release run during MVP 3 step 6,
  `Open62541Client.StartReturnsWithoutWaitingForConnectivity` hung in `client.stop()` (the worker
  thread waiting in open62541's `epoll_wait`) and had to be killed. It did not happen again in 750
  isolated runs or in later full runs; the cause is unknown (no debugger in this environment) and
  may be specific to the substitute open62541 1.4.18. If a run stalls, check for that test with
  `ps` and report it.
- Tool-call time limits: run `ctest` in the background and poll its log (§3).

## 3. Build, test, format, tidy

```bash
source ~/ieg-dev/env.sh       # PATH, IEG_MOSQUITTO, IEG_SIMULATOR_PYTHON, IEG_CMAKE_ARGS

# Build directories: always your own (build-ai-*), never the existing build/.
CC=gcc   CXX=g++     cmake -S . -B build-ai-gcc-debug   -G Ninja -DCMAKE_BUILD_TYPE=Debug   -DGATEWAY_WARNINGS_AS_ERRORS=ON $IEG_CMAKE_ARGS
CC=clang CXX=clang++ cmake -S . -B build-ai-clang-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug   -DGATEWAY_WARNINGS_AS_ERRORS=ON $IEG_CMAKE_ARGS
# Release: the same with -DCMAKE_BUILD_TYPE=Release and build-ai-*-release
cmake --build build-ai-gcc-debug --parallel

# Full suite (about 5 minutes here): in the background, then poll.
nohup ctest --test-dir build-ai-gcc-debug --output-on-failure > /tmp/ctest-gcc-debug.log 2>&1 &
grep -E 'tests passed|tests failed|Total Test time' /tmp/ctest-gcc-debug.log
grep -cE 'Skipped|Not Run' /tmp/ctest-gcc-debug.log        # must be 0

# Formatting (CI job "clang-format")
git ls-files '*.cpp' '*.hpp' '*.h' | xargs clang-format-18 --dry-run --Werror
git ls-files --eol | grep -v 'w/lf'                         # must print nothing

# clang-tidy (a clang build only), in the background: takes about 15 minutes
CC=clang CXX=clang++ cmake -S . -B build-ai-tidy -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DGATEWAY_ENABLE_CLANG_TIDY=ON -DCLANG_TIDY_EXE=$IEG_DEV/bin/clang-tidy-18 $IEG_CMAKE_ARGS
nohup cmake --build build-ai-tidy --parallel > /tmp/tidy.log 2>&1 &
grep -E 'warning:|error:' /tmp/tidy.log | sort -u   # must print nothing

# Sanitizers: the same script as the CI job "sanitizer" (GCC, Debug, full CTest with the real
# integration dependencies; IEG_REQUIRE_INTEGRATION=1 is required). Each takes 15-30 minutes.
CC=gcc CXX=g++ IEG_REQUIRE_INTEGRATION=1 scripts/ci/sanitizer-tests.sh asan build-ai-asan
CC=gcc CXX=g++ IEG_REQUIRE_INTEGRATION=1 scripts/ci/sanitizer-tests.sh tsan build-ai-tsan
```

`sanitizer-tests.sh tsan` runs the build and CTest under `setarch -R` (no address randomization):
GCC 13's ThreadSanitizer otherwise aborts with `FATAL: ThreadSanitizer: unexpected memory mapping`
on kernels with 32 bits of mmap randomization, including WSL 2. Its suppressions
(`scripts/ci/tsan-suppressions.txt`) cover third-party reports only; see the comments there.

Without `IEG_MOSQUITTO` and `IEG_SIMULATOR_PYTHON` the integration tests are skipped, not failed,
and CTest lists them as `Skipped` but still exits with success; `env.sh` sets both. With
`IEG_REQUIRE_INTEGRATION=1` (set in CI, together with `scripts/ci/check-integration-prereqs.sh`)
a missing dependency fails the integration tests instead. `clang` finds GCC 13's libstdc++ by itself here; if it ever reports
`'chrono' file not found`, add `-DCMAKE_CXX_FLAGS=--gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/13`.

clang-tidy baseline: zero. `.clang-tidy` sets `WarningsAsErrors: '*'`, so any diagnostic in project
code fails the build (and the CI job); third-party code is not analysed (see the comment there).
The six warnings of MVP 3 step 2 in `tests/persistence/sqlite_message_store_test.cpp` were fixed
in `2e63db9`.

## 4. If a download fails

Debian and Ubuntu keep only the versions of their current releases in the pool, so a file can
disappear (HTTP 404). Then find the current closest version in the `Sources` indices, for example:

```bash
curl -s https://deb.debian.org/debian/dists/sid/main/source/Sources.xz | xz -d \
  | awk '/^Package: open62541$/,/^$/' | grep -E '^(Version|Directory)| [0-9a-f]{64} .*orig'
```

(`trixie`, `sid` at `deb.debian.org/debian`; `noble`, `plucky`, `questing`, `resolute` at
`archive.ubuntu.com/ubuntu`, component `main` or `universe`). Update the file name and hash in
the script, rebuild from scratch and record the new version in your report. Not every file listed
in an index is downloadable (in our environment `paho.mqtt.c` 1.3.14–1.3.16 returned 404 on all
mirrors). An open62541 newer than 1.4.18 would also need the version in the generated override
changed (the script derives it from `O62541_VERSION`).

## 5. Setup script

```bash
# >>> ieg-dev-setup
#!/usr/bin/env bash
# Sets up a user-space build environment for industrial-edge-gateway (see docs/DEV_ENVIRONMENT.md).
# Idempotent: re-running skips what exists and always regenerates the CMake override.
set -euo pipefail

IEG_DEV="${IEG_DEV:-$HOME/ieg-dev}"
REPO="${REPO:-$(git rev-parse --show-toplevel 2>/dev/null || pwd)}"
[ -f "$REPO/cmake/Dependencies.cmake" ] || { echo "run from the repository (or set REPO)"; exit 1; }
mkdir -p "$IEG_DEV"/{apt/lists/partial,apt/archives/partial,apt/etc,sysroot,bin,deps/dl,deps/src,cmake-override}
log() { printf '\n== %s\n' "$*"; }

# ---- 1. System packages (user-level apt, no root) ----------------------------------------------
log "system packages"
cat > "$IEG_DEV/apt/etc/sources.list" <<'EOF'
deb http://archive.ubuntu.com/ubuntu noble main universe
deb http://archive.ubuntu.com/ubuntu noble-updates main universe
deb http://archive.ubuntu.com/ubuntu noble-security main universe
EOF
cat > "$IEG_DEV/apt/apt.conf" <<EOF
Dir::State "$IEG_DEV/apt";
Dir::State::Lists "$IEG_DEV/apt/lists";
Dir::State::status "/var/lib/dpkg/status";
Dir::Cache "$IEG_DEV/apt";
Dir::Cache::archives "$IEG_DEV/apt/archives";
Dir::Etc::SourceList "$IEG_DEV/apt/etc/sources.list";
Dir::Etc::SourceParts "/nonexistent";
Debug::NoLocking "true";
APT::Sandbox::User "$(id -un)";
EOF
export APT_CONFIG="$IEG_DEV/apt/apt.conf"
if [ ! -x "$IEG_DEV/sysroot/usr/lib/llvm-18/bin/clang" ]; then
    apt-get update -qq 2>&1 | grep -v 'Permission denied' || true
    # Only these packages are unpacked. apt's dependency closure would also bring newer core
    # libraries (libc6, libstdc++6, gcc-13), which must not be mixed with the running system.
    packages=(clang-18 clang-format-18 clang-tidy-18 libclang-common-18-dev libclang-cpp18
              libclang1-18 libllvm18 libclang-rt-18-dev libz3-4 libmbedtls-dev libmbedtls14t64
              libmbedx509-1t64 libmbedcrypto7t64 libmodbus-dev libmodbus5 libsqlite3-dev
              libsqlite3-0 mosquitto libmosquitto1 libwebsockets19t64 libdlt2 libwrap0 ninja-build)
    (cd "$IEG_DEV/apt/archives" && apt-get download -qq "${packages[@]}")
    for deb in "$IEG_DEV"/apt/archives/*.deb; do dpkg -x "$deb" "$IEG_DEV/sysroot"; done
fi

# ---- 2. Tool wrappers and env.sh ----------------------------------------------------------------
log "wrappers"
S="$IEG_DEV/sysroot"
wrap() { # name real-binary argv0
    cat > "$IEG_DEV/bin/$1" <<EOF
#!/bin/bash
export LD_LIBRARY_PATH="$S/usr/lib/x86_64-linux-gnu\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec -a "$3" "$2" "\$@"
EOF
    chmod +x "$IEG_DEV/bin/$1"
}
for name in clang clang-18 clang++ clang++-18; do wrap "$name" "$S/usr/lib/llvm-18/bin/clang" "$name"; done
wrap clang-format-18 "$S/usr/lib/llvm-18/bin/clang-format" clang-format-18
wrap clang-tidy-18 "$S/usr/lib/llvm-18/bin/clang-tidy" clang-tidy-18
wrap mosquitto "$S/usr/sbin/mosquitto" mosquitto # exec keeps the PID for the tests' signals
ln -sf "$S/usr/bin/ninja" "$IEG_DEV/bin/ninja"
cat > "$IEG_DEV/env.sh" <<EOF
export IEG_DEV="$IEG_DEV"
export PATH="$IEG_DEV/bin:\$PATH"
export IEG_MOSQUITTO="$IEG_DEV/bin/mosquitto"
export IEG_SIMULATOR_PYTHON="$IEG_DEV/simvenv/bin/python"
export IEG_CMAKE_ARGS="-DCMAKE_PREFIX_PATH=$S/usr -DCMAKE_MODULE_PATH=$IEG_DEV/cmake-override"
EOF
export PATH="$IEG_DEV/bin:$PATH"

# ---- 3. Substitute third-party sources (verified downloads) -------------------------------------
log "third-party sources"
DEB=https://deb.debian.org/debian/pool/main
UBU=http://archive.ubuntu.com/ubuntu/pool/universe
O62541_VERSION=1.4.18
downloads=(
  "$UBU/s/spdlog/spdlog_1.15.1+ds.orig.tar.xz f34f9b6c23efab87d9afa8acbc3cfeba3feba21db34e6bea4b9a1e0020a6c067"
  "$DEB/f/fmtlib/fmtlib_11.1.1+ds1.orig.tar.xz 7d8550c9c5fdc4d03d50b55e0697176a19d3f34a3070580fb54e282da1aca555"
  "$DEB/y/yaml-cpp/yaml-cpp_0.8.0+dfsg.orig.tar.xz 32c85a5f36633a9005b20261b35fccb0d8ec69e9ef16c67de7d5d007944e3709"
  "$DEB/n/nlohmann-json3/nlohmann-json3_3.11.3.orig.tar.gz 0d8ef5af7f9794e3263480193c491549b2ba6cc74bb018906202ada498a79406"
  "$DEB/g/googletest/googletest_1.16.0.orig.tar.gz 2f54382b5d13d6cd0be2afc524f1e510d37f8ba78c2d439c5bea64ef37e30d01"
  "$UBU/p/paho.mqtt.c/paho.mqtt.c_1.3.13.orig.tar.gz 47c77e95609812da82feee30db435c3b7c720d4fd3147d466ead126e657b6d9c"
  "$DEB/o/open62541/open62541_${O62541_VERSION}.orig.tar.gz fe4db1e13bb32c1030761efbdd5f917e616ae7b8c511787866ae846128c045ba"
  "$DEB/o/open62541/open62541_${O62541_VERSION}.orig-nodeset.tar.gz aaa7b0d318772ff99ca45f5b49d91d293670986f6172279dd6cc567b487d8850"
)
cd "$IEG_DEV/deps/dl"
for entry in "${downloads[@]}"; do
    url="${entry% *}"; sha="${entry#* }"; file="$(basename "$url")"
    [ -f "$file" ] || curl -fsSL --retry 3 -o "$file" "$url"
    echo "$sha  $file" | sha256sum -c --quiet - || { echo "checksum mismatch: $file"; exit 1; }
done
SRC="$IEG_DEV/deps/src"
cd "$SRC"
[ -d spdlog-1.15.1 ] || tar xf ../dl/spdlog_1.15.1+ds.orig.tar.xz
[ -d fmtlib-11.1.1+ds1 ] || tar xf ../dl/fmtlib_11.1.1+ds1.orig.tar.xz
[ -d jbeder-yaml-cpp-f732014 ] || tar xf ../dl/yaml-cpp_0.8.0+dfsg.orig.tar.xz
[ -d json-3.11.3 ] || tar xf ../dl/nlohmann-json3_3.11.3.orig.tar.gz
[ -d googletest-1.16.0 ] || tar xf ../dl/googletest_1.16.0.orig.tar.gz
if [ ! -d paho.mqtt.c-1.3.13 ]; then
    tar xf ../dl/paho.mqtt.c_1.3.13.orig.tar.gz
    # const getters as in paho >= 1.3.14 (signature change only)
    sed -i -E 's/(MQTTProperties_(hasProperty|propertyCount|getNumericValueAt|getNumericValue|getPropertyAt|getProperty)\()MQTTProperties \*props/\1const MQTTProperties *props/' \
        paho.mqtt.c-1.3.13/src/MQTTProperties.h paho.mqtt.c-1.3.13/src/MQTTProperties.c
fi
# spdlog: restore the bundled fmt that the Debian +ds repack removed
mkdir -p spdlog-1.15.1/include/spdlog/fmt/bundled
cp fmtlib-11.1.1+ds1/include/fmt/*.h spdlog-1.15.1/include/spdlog/fmt/bundled/
cp fmtlib-11.1.1+ds1/LICENSE spdlog-1.15.1/include/spdlog/fmt/bundled/fmt.license.rst

# ---- 4. open62541 amalgamation (upstream release recipe) ----------------------------------------
AMALGAMATION="$IEG_DEV/deps/open62541-${O62541_VERSION}-amalgamation"
if [ ! -f "$AMALGAMATION/open62541.c" ]; then
    log "open62541 ${O62541_VERSION} amalgamation"
    rm -rf "open62541-${O62541_VERSION}" UA-Nodeset-*
    tar xf "../dl/open62541_${O62541_VERSION}.orig.tar.gz"
    tar xf "../dl/open62541_${O62541_VERSION}.orig-nodeset.tar.gz"
    cd "open62541-${O62541_VERSION}"
    rmdir deps/ua-nodeset && ln -s "$(ls -d "$SRC"/UA-Nodeset-*)" deps/ua-nodeset
    # A tagged checkout gives the version string of a release build ("v1.4.18").
    git init -q && git add -A && git -c user.name=local -c user.email=local@localhost commit -qm orig \
        && git tag "v${O62541_VERSION}"
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=None -DUA_ENABLE_AMALGAMATION=ON \
        -DUA_NAMESPACE_ZERO=FULL -DUA_ENABLE_DATATYPES_ALL=ON -DUA_ENABLE_ENCRYPTION=MBEDTLS \
        -DUA_ENABLE_PUBSUB=ON -DUA_ENABLE_PUBSUB_ENCRYPTION=ON -DUA_ENABLE_PUBSUB_INFORMATIONMODEL=ON \
        -DCMAKE_PREFIX_PATH="$S/usr" > build.log 2>&1
    cmake --build build --target open62541-amalgamation-source open62541-amalgamation-header >> build.log 2>&1
    grep -q "^#define UA_OPEN62541_VERSION \"v${O62541_VERSION}\"$" build/open62541.h
    mkdir -p "$AMALGAMATION" && cp build/open62541.h build/open62541.c "$AMALGAMATION/"
    cd "$SRC"
fi

# ---- 5. CMake override of cmake/Dependencies.cmake ----------------------------------------------
log "cmake override"
python3 - "$REPO/cmake/Dependencies.cmake" "$IEG_DEV/cmake-override/Dependencies.cmake" \
    "$SRC" "$AMALGAMATION" "$O62541_VERSION" <<'PY'
import re, sys
source, target, src, amalgamation, version = sys.argv[1:]
s = open(source).read()
sources = {"spdlog": "spdlog-1.15.1", "yaml-cpp": "jbeder-yaml-cpp-f732014",
           "nlohmann_json": "json-3.11.3", "paho_mqtt_c": "paho.mqtt.c-1.3.13",
           "googletest": "googletest-1.16.0"}
for name, directory in sources.items():
    pattern = re.compile(r"FetchContent_Declare\(\n(\s*)%s\n\s*URL [^\n]+\n\s*URL_HASH [^\n]+\n"
                         r"(\s*DOWNLOAD_EXTRACT_TIMESTAMP TRUE\n)?" % re.escape(name))
    m = pattern.search(s)
    if not m:
        sys.exit("override: FetchContent_Declare(%s) not found; update the script" % name)
    s = s[:m.start()] + "FetchContent_Declare(\n%s%s\n%sSOURCE_DIR %s/%s\n" % (
        m.group(1), name, m.group(1), src, directory) + s[m.end():]
s, n = re.subn(r"set\(GATEWAY_OPEN62541_VERSION [0-9.]+\)", "set(GATEWAY_OPEN62541_VERSION %s)" % version, s)
pattern = re.compile(r"FetchContent_Declare\(\n  open62541_header\n.*?DOWNLOAD_NO_EXTRACT TRUE\)\n"
                     r"FetchContent_Declare\(\n  open62541_source\n.*?DOWNLOAD_NO_EXTRACT TRUE\)\n", re.S)
if n != 1 or not pattern.search(s):
    sys.exit("override: open62541 declarations not found; update the script")
s = pattern.sub("FetchContent_Declare(open62541_header SOURCE_DIR %s)\n"
                "FetchContent_Declare(open62541_source SOURCE_DIR %s)\n" % (amalgamation, amalgamation), s)
anchor = "FetchContent_MakeAvailable(paho_mqtt_c)\n"
if anchor not in s:
    sys.exit("override: paho anchor not found; update the script")
s = s.replace(anchor, anchor + "if(NOT TARGET eclipse-paho-mqtt-c::paho-mqtt3a-static)\n"
              "  add_library(eclipse-paho-mqtt-c::paho-mqtt3a-static ALIAS paho-mqtt3a-static)\nendif()\n")
open(target, "w").write("# GENERATED local override (docs/DEV_ENVIRONMENT.md); not part of the repository.\n" + s)
PY

# ---- 6. OPC UA simulator venv (integration tests) -----------------------------------------------
log "simulator venv"
[ -x "$IEG_DEV/simvenv/bin/python" ] || python3.12 -m venv "$IEG_DEV/simvenv"
"$IEG_DEV/simvenv/bin/pip" install -q -r "$REPO/simulator/requirements.txt"

log "smoke checks"
clang++ --version | head -1
clang-format-18 --version
mosquitto -h 2>&1 | head -1 || true
"$IEG_DEV/simvenv/bin/python" -c "import asyncua; print('asyncua ok')"
echo "done: source $IEG_DEV/env.sh"
# <<< ieg-dev-setup
```
