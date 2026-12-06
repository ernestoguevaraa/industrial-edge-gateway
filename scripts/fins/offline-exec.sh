#!/usr/bin/env bash
# Runs a command with NO network access except loopback: a new (unprivileged) user + network
# namespace whose only interface is `lo`, brought up with a Python standard-library ioctl (no
# `ip` tool needed). Used to prove that the standalone FINS build and tests need no Internet.
# Usage: scripts/fins/offline-exec.sh <command> [args...]
set -euo pipefail
if [ "$#" -eq 0 ]; then
    echo "usage: $0 <command> [args...]" >&2
    exit 2
fi
exec unshare --map-root-user --net -- bash -c '
python3 - <<"PY"
import fcntl, socket, struct
SIOCGIFFLAGS, SIOCSIFFLAGS, IFF_UP = 0x8913, 0x8914, 0x1
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
    req = struct.pack("16sH14x", b"lo", 0)
    flags = struct.unpack("16sH14x", fcntl.ioctl(s, SIOCGIFFLAGS, req))[1]
    fcntl.ioctl(s, SIOCSIFFLAGS, struct.pack("16sH14x", b"lo", flags | IFF_UP))
PY
exec "$@"' offline-exec "$@"
