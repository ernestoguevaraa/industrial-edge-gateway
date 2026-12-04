"""SLMP 3E binary framing: the read-only subset the gateway uses (Device Read of D registers).

Written independently of the gateway's C++ codec (gateway/src/slmp/slmp_frame.cpp), byte by
byte from the frame layout in docs/MVP5_SLMP_DESIGN.md §2, so the integration tests cross-check
two implementations. Multi-byte fields are little-endian.

Request:  50 00 | network station module_io(2) multidrop | data_length(2) |
          monitoring_timer(2) command(2) subcommand(2) request_data...
Response: D0 00 | the request's routing echoed | data_length(2) | end_code(2) | data
          (data = the words on success, 9 bytes of error information on failure)
"""

from __future__ import annotations

import struct
from dataclasses import dataclass
from typing import Callable, Sequence

REQUEST_SUBHEADER = b"\x50\x00"
RESPONSE_SUBHEADER = b"\xd0\x00"
HEADER_SIZE = 9
# monitoring timer + command + subcommand
COMMAND_PREFIX_SIZE = 6
# Larger request data lengths are treated as a framing error (the connection is closed) instead
# of buffering arbitrary amounts; a Device Read needs 12 bytes.
MAX_REQUEST_DATA_LENGTH = 2048

DEVICE_READ = 0x0401
SUBCOMMAND_WORD_UNITS = 0x0000
DEVICE_CODE_D = 0xA8
MAX_WORDS_PER_READ = 960
DEVICE_READ_DATA_SIZE = 6  # head device (3) + device code (1) + points (2)

# End codes of this simulator. They are modelled on the MELSEC/SLMP error-code families but are
# the SIMULATOR's choice: do not use this table to interpret a real PLC's end codes (see the
# PLC/module manual). The gateway treats every nonzero code alike (a failed read, raw code kept).
END_OK = 0x0000
END_POINTS_OUT_OF_RANGE = 0xC051  # number of points 0 or above 960
END_ADDRESS_OUT_OF_RANGE = 0xC056  # the read exceeds the D range
END_COMMAND_NOT_SUPPORTED = 0xC059  # command or subcommand not supported
END_DEVICE_NOT_SUPPORTED = 0xC05C  # device code other than D
END_DATA_LENGTH = 0xC061  # request data length does not fit the command
END_ROUTE_NOT_SERVED = 0x4A01  # request destination other than the simulated station


class FramingError(ValueError):
    """The bytes are not an SLMP 3E binary request; the connection cannot continue."""


@dataclass(frozen=True)
class Route:
    """Request destination: network, station, module I/O, multidrop."""

    network: int = 0x00
    station: int = 0xFF
    module_io: int = 0x03FF
    multidrop: int = 0x00

    def encode(self) -> bytes:
        return struct.pack("<BBHB", self.network, self.station, self.module_io, self.multidrop)

    @classmethod
    def decode(cls, data: bytes) -> "Route":
        network, station, module_io, multidrop = struct.unpack("<BBHB", data)
        return cls(network, station, module_io, multidrop)


# The default request destination: the CPU of the station the client is connected to.
OWN_STATION = Route()


@dataclass(frozen=True)
class RequestHeader:
    route: Route
    data_length: int


@dataclass(frozen=True)
class Response:
    end_code: int
    data: bytes


def parse_header(header: bytes) -> RequestHeader:
    """The 9-byte request header. Raises FramingError for anything but a 3E binary request."""
    if len(header) != HEADER_SIZE:
        raise FramingError(f"header must be {HEADER_SIZE} bytes, got {len(header)}")
    if header[:2] != REQUEST_SUBHEADER:
        raise FramingError(f"subheader {header[:2].hex(' ')} is not 50 00 (3E binary request)")
    (data_length,) = struct.unpack_from("<H", header, 7)
    if not COMMAND_PREFIX_SIZE <= data_length <= MAX_REQUEST_DATA_LENGTH:
        raise FramingError(
            f"request data length {data_length} outside {COMMAND_PREFIX_SIZE}.."
            f"{MAX_REQUEST_DATA_LENGTH}"
        )
    return RequestHeader(Route.decode(header[2:7]), data_length)


def encode_response(route: Route, response: Response) -> bytes:
    body = struct.pack("<H", response.end_code) + response.data
    return RESPONSE_SUBHEADER + route.encode() + struct.pack("<H", len(body)) + body


def error_information(route: Route, command: int, subcommand: int) -> bytes:
    """The 9 bytes appended to a failure response: the failed request's routing and command."""
    return route.encode() + struct.pack("<HH", command, subcommand)


def words_to_bytes(words: Sequence[int]) -> bytes:
    return struct.pack(f"<{len(words)}H", *words)


# read_words(start, count) -> the D words D[start]..D[start + count - 1]
WordReader = Callable[[int, int], Sequence[int]]


def handle_request(
    header: RequestHeader,
    body: bytes,
    served_route: Route,
    d_points: int,
    read_words: WordReader,
) -> Response:
    """Executes one request (its `data_length` bytes after the header)."""
    if len(body) != header.data_length or len(body) < COMMAND_PREFIX_SIZE:
        raise FramingError("request body does not match the header's data length")
    _monitoring_timer, command, subcommand = struct.unpack_from("<HHH", body, 0)

    def failure(end_code: int) -> Response:
        return Response(end_code, error_information(header.route, command, subcommand))

    if header.route != served_route:
        return failure(END_ROUTE_NOT_SERVED)
    if command != DEVICE_READ or subcommand != SUBCOMMAND_WORD_UNITS:
        return failure(END_COMMAND_NOT_SUPPORTED)
    request = body[COMMAND_PREFIX_SIZE:]
    if len(request) != DEVICE_READ_DATA_SIZE:
        return failure(END_DATA_LENGTH)
    head = request[0] | request[1] << 8 | request[2] << 16
    device_code = request[3]
    (points,) = struct.unpack_from("<H", request, 4)
    if device_code != DEVICE_CODE_D:
        return failure(END_DEVICE_NOT_SUPPORTED)
    if not 1 <= points <= MAX_WORDS_PER_READ:
        return failure(END_POINTS_OUT_OF_RANGE)
    if head + points > d_points:
        return failure(END_ADDRESS_OUT_OF_RANGE)
    return Response(END_OK, words_to_bytes(read_words(head, points)))


def encode_device_read_request(
    route: Route, head: int, points: int, monitoring_timer: int = 0x0004
) -> bytes:
    """A Device Read request for D words (used by the health check and the tests)."""
    body = struct.pack(
        "<HHH", monitoring_timer, DEVICE_READ, SUBCOMMAND_WORD_UNITS
    ) + bytes((head & 0xFF, head >> 8 & 0xFF, head >> 16 & 0xFF, DEVICE_CODE_D)) + struct.pack(
        "<H", points
    )
    return REQUEST_SUBHEADER + route.encode() + struct.pack("<H", len(body)) + body
