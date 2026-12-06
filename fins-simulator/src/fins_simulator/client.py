"""Minimal read-only FINS/UDP client: one Memory Area Read of DM words (01 01, area 0x82).

Used by the container health check and usable as a probe against the simulator:

    python -m fins_simulator.client --port 9600 --plc-node 10 --gateway-node 20 29001 8

prints {"end_code": "0x0000", "words": [...]} and exits 0 for end code 0x0000, 3 for a nonzero
end code and 1 when no matching response arrives. It can only send reads.
"""

from __future__ import annotations

import argparse
import json
import socket
import sys
import time
from collections.abc import Sequence
from dataclasses import dataclass

from fins_simulator.protocol import (
    DM_WORD_AREA,
    HEADER_SIZE,
    MEMORY_AREA_READ,
    RESPONSE_PREFIX_SIZE,
    FinsAddress,
    Header,
    encode_header,
    parse_header,
)


@dataclass(frozen=True)
class ReadResult:
    end_code: int
    words: tuple[int, ...]


def encode_dm_read(
    plc: FinsAddress, gateway: FinsAddress, sid: int, start: int, count: int
) -> bytes:
    header = Header(icf=0x80, rsv=0x00, gct=0x02, destination=plc, source=gateway, sid=sid)
    return (
        encode_header(header)
        + MEMORY_AREA_READ.to_bytes(2, "big")
        + bytes((DM_WORD_AREA,))
        + start.to_bytes(2, "big")
        + b"\x00"
        + count.to_bytes(2, "big")
    )


def _matches(datagram: bytes, plc: FinsAddress, gateway: FinsAddress, sid: int) -> bool:
    if len(datagram) < RESPONSE_PREFIX_SIZE:
        return False
    header = parse_header(datagram)
    return (
        header.is_response
        and header.destination == gateway
        and header.source == plc
        and header.sid == sid
        and int.from_bytes(datagram[HEADER_SIZE : HEADER_SIZE + 2], "big") == MEMORY_AREA_READ
    )


def read_dm(
    host: str,
    port: int,
    start: int,
    count: int,
    *,
    plc: FinsAddress,
    gateway: FinsAddress,
    sid: int = 0x01,
    timeout_s: float = 2.0,
    local_port: int = 0,
) -> ReadResult:
    """Sends one read and waits for the matching response (sender, route, SID, command echo).

    Raises TimeoutError when none arrives in time and ValueError when the matching response has
    the wrong length for a successful read.
    """
    address = socket.gethostbyname(host)
    request = encode_dm_read(plc, gateway, sid, start, count)
    deadline = time.monotonic() + timeout_s
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        if local_port:
            sock.bind(("", local_port))
        sock.sendto(request, (address, port))
        while (remaining := deadline - time.monotonic()) > 0:
            sock.settimeout(remaining)
            try:
                datagram, sender = sock.recvfrom(65_536)
            except TimeoutError:
                break
            if sender != (address, port) or not _matches(datagram, plc, gateway, sid):
                continue
            end_code = int.from_bytes(datagram[12:14], "big")
            if end_code != 0:
                return ReadResult(end_code, ())
            expected = RESPONSE_PREFIX_SIZE + 2 * count
            if len(datagram) != expected:
                raise ValueError(f"response of {len(datagram)} bytes, expected {expected}")
            data = datagram[RESPONSE_PREFIX_SIZE:]
            words = tuple(int.from_bytes(data[i : i + 2], "big") for i in range(0, len(data), 2))
            return ReadResult(end_code, words)
    raise TimeoutError(f"no matching response from {host}:{port} within {timeout_s} s")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="python -m fins_simulator.client",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("start", type=int, help="first DM word (decimal, D29001 = 29001)")
    parser.add_argument("count", type=int, nargs="?", default=1, help="number of words")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9600)
    parser.add_argument("--plc-network", type=int, default=0)
    parser.add_argument("--plc-node", type=int, default=10)
    parser.add_argument("--plc-unit", type=int, default=0)
    parser.add_argument("--gateway-node", type=int, default=20)
    parser.add_argument("--sid", type=int, default=1)
    parser.add_argument("--local-port", type=int, default=0)
    parser.add_argument("--timeout-s", type=float, default=2.0)
    args = parser.parse_args(argv)
    if not (0 <= args.start <= 0xFFFF and 1 <= args.count <= 999 and 0 <= args.sid <= 0xFF):
        parser.error("start must be 0..65535, count 1..999 and sid 0..255")
    plc = FinsAddress(args.plc_network, args.plc_node, args.plc_unit)
    gateway = FinsAddress(args.plc_network, args.gateway_node, 0)
    try:
        result = read_dm(
            args.host,
            args.port,
            args.start,
            args.count,
            plc=plc,
            gateway=gateway,
            sid=args.sid,
            timeout_s=args.timeout_s,
            local_port=args.local_port,
        )
    except (OSError, ValueError) as error:  # TimeoutError is an OSError
        print(json.dumps({"error": str(error)}))
        return 1
    print(json.dumps({"end_code": f"0x{result.end_code:04X}", "words": list(result.words)}))
    return 0 if result.end_code == 0 else 3


if __name__ == "__main__":
    sys.exit(main())
