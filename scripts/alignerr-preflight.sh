#!/usr/bin/env bash
# Offline, read-only environment inventory for AI coding sandboxes.
# Does not download, install, invoke apt, or configure the full gateway.
set -u

ok=0
warn=0
fail=0

pass() { printf 'PASS  %s\n' "$1"; ok=$((ok + 1)); }
note() { printf 'WARN  %s\n' "$1"; warn=$((warn + 1)); }
bad()  { printf 'FAIL  %s\n' "$1"; fail=$((fail + 1)); }
has()  { command -v "$1" >/dev/null 2>&1; }

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
printf 'Industrial Edge Gateway — offline sandbox preflight\n'
printf 'Repository: %s\n' "$repo_root"
printf 'Date (UTC): %s\n\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')"

printf '%s\n' '== Host and tools =='
if has uname; then uname -sm; else note 'uname unavailable'; fi
if has g++; then
  printf 'g++: '; g++ -dumpfullversion -dumpversion
else
  bad 'g++ unavailable (required for standalone FINS C++20 build)'
fi
if has cmake; then
  cmake --version | head -n 1
else
  note 'cmake unavailable (standalone direct g++ compilation may still work)'
fi
if has python3; then
  python3 --version 2>&1
else
  note 'python3 unavailable (Python FINS simulator cannot run)'
fi
for tool in clang++ clang-format clang-tidy docker git; do
  if has "$tool"; then
    pass "$tool found"
  else
    note "$tool missing (optional for standalone FINS; needed for some full-repo workflows)"
  fi
done

printf '\n%s\n' '== Native headers and link libraries (full gateway) =='
check_native() {
  local label="$1" header="$2" libs="$3"
  if ! has cc; then note "$label: cannot probe; C compiler missing"; return; fi
  local tmpc tmpe rc
  tmpc="$(mktemp /tmp/ieg-native-XXXXXX.c)" || { note "$label: cannot allocate temporary file"; return; }
  tmpe="${tmpc%.c}"
  printf '#include <%s>\nint main(void) {return 0;}\n' "$header" > "$tmpc"
  # Deliberate word splitting for the fixed, non-user-controlled link flags.
  # shellcheck disable=SC2086
  if cc "$tmpc" -o "$tmpe" $libs >/dev/null 2>&1; then
    pass "$label headers + link libraries available (version still unverified)"
  else
    note "$label headers/library missing or unusable for full gateway"
  fi
  rm -f -- "$tmpc" "$tmpe"
}
check_native 'mbedTLS' 'mbedtls/ssl.h' '-lmbedtls -lmbedx509 -lmbedcrypto'
check_native 'libmodbus' 'modbus/modbus.h' '-lmodbus'
check_native 'SQLite3' 'sqlite3.h' '-lsqlite3'

printf '\n%s\n' '== Standalone C++20 compilation =='
if has g++; then
  cpp="$(mktemp /tmp/ieg-cxx20-XXXXXX.cpp)" || exit 1
  exe="${cpp%.cpp}"
  cat > "$cpp" <<'CPP'
#include <array>
#include <bit>
#include <cstdint>
int main() {
  constexpr std::array<std::uint8_t, 2> words{0x12, 0x34};
  static_assert((static_cast<unsigned>(words[0]) << 8 | words[1]) == 0x1234);
  return std::endian::native == std::endian::little ||
                 std::endian::native == std::endian::big ? 0 : 1;
}
CPP
  if g++ -std=c++20 -Wall -Wextra -Werror -pedantic "$cpp" -o "$exe" >/dev/null 2>&1 && "$exe"; then
    pass 'GCC can compile and execute standalone C++20 with -Werror'
  else
    bad 'Standalone C++20 compilation/execution failed'
  fi
  rm -f -- "$cpp" "$exe"
fi

printf '\n%s\n' '== Local UDP loopback (no external network required) =='
if has python3; then
  if python3 - <<'PY'
import socket
receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sender = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    receiver.settimeout(2.0)
    receiver.bind(("127.0.0.1", 0))
    sender.sendto(b"fins-preflight", receiver.getsockname())
    payload, _ = receiver.recvfrom(128)
    assert payload == b"fins-preflight"
finally:
    sender.close()
    receiver.close()
PY
  then
    pass 'UDP datagram exchange on 127.0.0.1 works'
  else
    note 'UDP loopback exchange failed; real local simulator tests may be blocked'
  fi
fi

printf '\n%s\n' '== Known build constraints =='
if [ -f "$repo_root/cmake/Dependencies.cmake" ]; then
  if grep -Eq 'FetchContent_Declare|https?://' "$repo_root/cmake/Dependencies.cmake"; then
    note 'Main CMake uses remote FetchContent URLs; without cached sources, full configure will fail offline'
  fi
fi
if [ -f "$repo_root/docs/DEV_ENVIRONMENT.md" ]; then
  note 'docs/DEV_ENVIRONMENT.md describes HTTP package downloads; not applicable when ALL outbound Internet access is disabled'
fi
printf '\nResults: %s PASS, %s WARN, %s FAIL\n' "$ok" "$warn" "$fail"
printf '%s\n' 'This is diagnostic only: PASS does not certify a complete gateway build.'
printf '%s\n' 'WARNs are expected in restricted sandboxes. FAIL means core standalone prerequisites failed.'
if [ "$fail" -gt 0 ]; then exit 1; fi
exit 0
