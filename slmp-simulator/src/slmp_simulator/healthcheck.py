"""Container health check: performs a real SLMP Device Read (D0, one word).

Exit code 0 when the simulator answers with a valid success response, 1 otherwise.
"""

from __future__ import annotations

import os
import socket
import struct
import sys

from slmp_simulator.protocol import (
    HEADER_SIZE,
    RESPONSE_SUBHEADER,
    OWN_STATION,
    Route,
    encode_device_read_request,
)


def _receive_exactly(connection: socket.socket, size: int) -> bytes:
    data = b""
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        if not chunk:
            raise ConnectionError("connection closed before a complete response")
        data += chunk
    return data


def check(host: str, port: int, route: Route = OWN_STATION, timeout_s: float = 2.0) -> bool:
    """True if the server answers a one-word read of D0 with end code 0."""
    with socket.create_connection((host, port), timeout=timeout_s) as connection:
        connection.sendall(encode_device_read_request(route, 0, 1))
        header = _receive_exactly(connection, HEADER_SIZE)
        (length,) = struct.unpack_from("<H", header, 7)
        data = _receive_exactly(connection, length)
    return (
        header[:2] == RESPONSE_SUBHEADER
        and header[2:7] == route.encode()
        and length == 4
        and data[:2] == b"\x00\x00"
    )


def main() -> int:
    try:
        port = int(os.environ.get("SLMP_SIM_PORT", "5000"), 0)
        route = Route(
            int(os.environ.get("SLMP_SIM_NETWORK", "0"), 0),
            int(os.environ.get("SLMP_SIM_STATION", "0xFF"), 0),
            int(os.environ.get("SLMP_SIM_MODULE_IO", "0x03FF"), 0),
            int(os.environ.get("SLMP_SIM_MULTIDROP", "0"), 0),
        )
        return 0 if check("127.0.0.1", port, route) else 1
    except (OSError, ValueError):
        return 1


if __name__ == "__main__":
    sys.exit(main())
