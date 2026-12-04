"""SLMP 3E binary framing, checked against the byte fixtures of docs/MVP5_SLMP_DESIGN.md §2."""

import struct

import pytest

from slmp_simulator.protocol import (
    END_ADDRESS_OUT_OF_RANGE,
    END_COMMAND_NOT_SUPPORTED,
    END_DATA_LENGTH,
    END_DEVICE_NOT_SUPPORTED,
    END_POINTS_OUT_OF_RANGE,
    END_ROUTE_NOT_SERVED,
    OWN_STATION,
    FramingError,
    Response,
    Route,
    encode_device_read_request,
    encode_response,
    handle_request,
    parse_header,
)

# Fixture A: read D100..D109 from the connected station's CPU, monitoring timer 0x0010.
FIXTURE_A = bytes.fromhex("5000 00 FF FF03 00 0C00 1000 0104 0000 640000 A8 0A00")
# Fixture B: routed request, D0x123456, 960 points, monitoring timer 4.
FIXTURE_B = bytes.fromhex("5000 01 02 E003 05 0C00 0400 0104 0000 563412 A8 C003")
ROUTED = Route(network=0x01, station=0x02, module_io=0x03E0, multidrop=0x05)


def counting(start: int, count: int) -> list[int]:
    return [(start + i) & 0xFFFF for i in range(count)]


def execute(request: bytes, served: Route = OWN_STATION, d_points: int = 8000) -> Response:
    header = parse_header(request[:9])
    return handle_request(header, request[9:], served, d_points, counting)


def test_fixture_a_request_is_what_the_encoder_produces():
    assert encode_device_read_request(Route(), 100, 10, monitoring_timer=0x0010) == FIXTURE_A


def test_fixture_b_request_is_what_the_encoder_produces():
    assert encode_device_read_request(ROUTED, 0x123456, 960, monitoring_timer=4) == FIXTURE_B


def test_parses_the_header():
    header = parse_header(FIXTURE_B[:9])
    assert header.route == ROUTED
    assert header.data_length == 12


def test_success_response_matches_the_design_fixture():
    # D0 00 00 FF FF 03 00 06 00 | 00 00 | 01 00 34 12
    response = Response(0, struct.pack("<2H", 0x0001, 0x1234))
    assert encode_response(Route(), response) == bytes.fromhex("D000 00 FF FF03 00 0600 0000 0100 3412")


def test_error_response_matches_the_design_fixture():
    # D0 00 00 FF FF 03 00 0B 00 | 51 C0 | 00 FF FF 03 00 01 04 00 00
    request = encode_device_read_request(Route(), 0, 0)
    response = execute(request)
    assert response.end_code == END_POINTS_OUT_OF_RANGE == 0xC051
    assert encode_response(Route(), response) == bytes.fromhex(
        "D000 00 FF FF03 00 0B00 51C0 00 FF FF03 00 0104 0000"
    )


def test_reads_d_words_little_endian():
    response = execute(FIXTURE_A)
    assert response.end_code == 0
    assert response.data == struct.pack("<10H", *range(100, 110))


def test_reads_24_bit_addresses_within_a_large_range():
    response = execute(FIXTURE_B, served=ROUTED, d_points=1 << 24)
    assert response.end_code == 0
    assert len(response.data) == 2 * 960


@pytest.mark.parametrize(
    ("head", "points", "d_points", "end_code"),
    [
        (0, 0, 8000, END_POINTS_OUT_OF_RANGE),
        (0, 961, 8000, END_POINTS_OUT_OF_RANGE),
        (7999, 2, 8000, END_ADDRESS_OUT_OF_RANGE),
        (8000, 1, 8000, END_ADDRESS_OUT_OF_RANGE),
        (7999, 1, 8000, 0),
        (0, 960, 960, 0),
    ],
)
def test_range_checks(head, points, d_points, end_code):
    response = execute(encode_device_read_request(Route(), head, points), d_points=d_points)
    assert response.end_code == end_code


def test_unsupported_command_subcommand_and_device():
    write = bytearray(FIXTURE_A)
    write[11:13] = (0x1401).to_bytes(2, "little")  # Device Write
    assert execute(bytes(write)).end_code == END_COMMAND_NOT_SUPPORTED
    bits = bytearray(FIXTURE_A)
    bits[13:15] = (0x0001).to_bytes(2, "little")  # bit units
    assert execute(bytes(bits)).end_code == END_COMMAND_NOT_SUPPORTED
    m_device = bytearray(FIXTURE_A)
    m_device[18] = 0x90  # M
    response = execute(bytes(m_device))
    assert response.end_code == END_DEVICE_NOT_SUPPORTED
    # Error information: routing + command + subcommand of the failed request.
    assert response.data == bytes.fromhex("00 FF FF03 00 0104 0000")


def test_wrong_request_data_length_for_the_command():
    short = FIXTURE_A[:-1]
    short = short[:7] + (len(short) - 9).to_bytes(2, "little") + short[9:]
    assert execute(short).end_code == END_DATA_LENGTH


def test_other_routes_are_not_served_but_echoed():
    response = execute(FIXTURE_B, served=Route(), d_points=1 << 24)
    assert response.end_code == END_ROUTE_NOT_SERVED
    assert encode_response(ROUTED, response)[2:7] == ROUTED.encode()


@pytest.mark.parametrize(
    "header",
    [
        bytes.fromhex("D000 00 FF FF03 00 0C00"),  # a response subheader
        bytes.fromhex("5400 00 FF FF03 00 0C00"),  # 4E request subheader
        b"500000FF",  # ASCII code, not binary
        bytes.fromhex("5000 00 FF FF03 00 0500"),  # data length below the command prefix
        bytes.fromhex("5000 00 FF FF03 00 0108"),  # data length above the bound
    ],
)
def test_framing_errors(header):
    with pytest.raises(FramingError):
        parse_header(header.ljust(9, b"\x00"))
