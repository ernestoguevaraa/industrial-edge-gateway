"""FINS request handling (no I/O), anchored on docs/references/omron-fins/TEST_VECTORS.md."""

import pytest

from fins_simulator.protocol import (
    DmRead,
    FinsAddress,
    FrameError,
    Header,
    Limits,
    encode_header,
    handle_datagram,
    parse_header,
)

PLC = FinsAddress(network=0, node=0x0A, unit=0)  # fixture A: PLC node 10, gateway node 20
MEMORY = {29001: 0x1234, 29002: 0xABCD, 29005: 0xFFFE}


def read_memory(start: int, count: int) -> list[int]:
    return [MEMORY.get(address, 0) for address in range(start, start + count)]


DEFAULT_LIMITS = Limits()


def handle(datagram: bytes, limits: Limits = DEFAULT_LIMITS, plc: FinsAddress = PLC):
    return handle_datagram(datagram, plc, limits, read_memory)


def hexbytes(text: str) -> bytes:
    return bytes.fromhex(text.replace(" ", ""))


# Fixture A: read D29001 (0x7149) and D29002, SID 0x01.
FIXTURE_A_REQUEST = hexbytes("80 00 02 00 0A 00 00 14 00 01  01 01 82 71 49 00 00 02")
FIXTURE_A_RESPONSE = hexbytes("C0 00 02 00 14 00 00 0A 00 01  01 01 00 00 12 34 AB CD")


def request(body: str, header: str = "80 00 02 00 0A 00 00 14 00 01") -> bytes:
    return hexbytes(header + body)


def test_fixture_a_response_is_byte_exact():
    outcome = handle(FIXTURE_A_REQUEST)
    assert outcome.response == FIXTURE_A_RESPONSE
    assert outcome.end_code == 0x0000
    assert outcome.command == 0x0101
    assert outcome.read == DmRead(start=29001, count=2)
    assert outcome.ignored is None


def test_fixture_b_single_word():
    outcome = handle(request("01 01 82 71 4D 00 00 01"))
    assert outcome.response == hexbytes("C0 00 02 00 14 00 00 0A 00 01 01 01 00 00 FF FE")


def test_unmapped_words_read_as_zero():
    outcome = handle(request("01 01 82 00 00 00 00 03"))  # D0..D2
    assert outcome.response[12:] == hexbytes("00 00 00 00 00 00 00 00")


def test_response_mirrors_routed_addresses_and_sid():
    # Request from network 3 node 20 unit 5 to network 0 (local) node 10, SID 0xFE.
    outcome = handle(request("01 01 82 71 49 00 00 01", header="80 00 02 00 0A 00 03 14 05 FE"))
    assert outcome.response[:10] == hexbytes("C0 00 02 03 14 05 00 0A 00 FE")


def test_configured_network_or_local_network_is_accepted():
    plc = FinsAddress(network=5, node=0x0A, unit=0)
    local = handle(
        request("01 01 82 71 49 00 00 01", header="80 00 02 00 0A 00 00 14 00 01"), plc=plc
    )
    routed = handle(
        request("01 01 82 71 49 00 00 01", header="80 00 02 05 0A 00 05 14 00 01"), plc=plc
    )
    other = handle(
        request("01 01 82 71 49 00 00 01", header="80 00 02 06 0A 00 05 14 00 01"), plc=plc
    )
    assert local.end_code == routed.end_code == 0
    assert routed.response[3:6] == hexbytes("05 14 00") and routed.response[6:9] == hexbytes(
        "05 0A 00"
    )
    assert other.response is None and other.ignored == "destination_mismatch"


def test_the_gct_of_the_request_does_not_matter():
    outcome = handle(request("01 01 82 71 49 00 00 01", header="80 00 07 00 0A 00 00 14 00 01"))
    assert outcome.end_code == 0 and outcome.response[2] == 0x02


@pytest.mark.parametrize(
    ("body", "limits", "end_code"),
    [
        ("01 01 82 80 00 00 00 01", Limits(), 0x1103),  # D32768: first word outside the area
        ("01 01 82 7F FF 00 00 02", Limits(), 0x1104),  # D32767..D32768: last word outside
        ("01 01 82 00 00 00 00 0A", Limits(dm_area_words=9), 0x1104),
        ("01 01 82 00 00 00 03 E8", Limits(), 0x110B),  # 1000 words > 999
        ("01 01 82 00 00 00 00 0B", Limits(max_words_per_read=10), 0x110B),
        ("01 01 B0 00 00 00 00 01", Limits(), 0x1101),  # CIO area: not served
        ("01 01 02 00 00 00 00 01", Limits(), 0x1101),  # DM bit area: not served
        ("01 01 82 00 00 05 00 01", Limits(), 0x110C),  # bit position must be 00
        ("01 01 82 00 00 00 00", Limits(), 0x1002),  # one parameter byte missing
        ("01 01", Limits(), 0x1002),
        ("01 01 82 00 00 00 00 01 00", Limits(), 0x1001),  # one byte too many
    ],
)
def test_invalid_reads_get_an_end_code_and_no_data(body, limits, end_code):
    outcome = handle(request(body), limits)
    assert outcome.end_code == end_code
    assert outcome.response == hexbytes("C0 00 02 00 14 00 00 0A 00 01 01 01") + end_code.to_bytes(
        2, "big"
    )


def test_largest_read_at_the_end_of_the_area_is_served():
    outcome = handle(request("01 01 82 7C 19 00 03 E7"))  # D31769 + 999 words = D32767
    assert outcome.end_code == 0
    assert len(outcome.response) == 14 + 2 * 999


def test_full_65536_word_area_reaches_d65535():
    outcome = handle(request("01 01 82 FF FF 00 00 01"), Limits(dm_area_words=65_536))
    assert outcome.end_code == 0 and len(outcome.response) == 16


def test_zero_count_is_a_normal_completion_without_data():
    outcome = handle(request("01 01 82 71 49 00 00 00"))
    assert outcome.end_code == 0 and len(outcome.response) == 14


@pytest.mark.parametrize("command", ["01 02", "01 03", "04 01", "05 01", "23 01"])
def test_other_commands_are_not_supported_and_never_touch_memory(command):
    def forbidden(start: int, count: int) -> list[int]:
        raise AssertionError("memory must not be accessed")

    # Memory Area Write of D29001 := 0x0000 must be refused like every other command.
    datagram = request(command + " 82 71 49 00 00 01 00 00")
    outcome = handle_datagram(datagram, PLC, Limits(), forbidden)
    assert outcome.end_code == 0x0401
    assert outcome.response == hexbytes("C0 00 02 00 14 00 00 0A 00 01") + hexbytes(
        command
    ) + hexbytes("04 01")
    assert MEMORY[29001] == 0x1234


@pytest.mark.parametrize(
    ("datagram", "reason"),
    [
        (b"", "too_short"),
        (hexbytes("80 00 02 00 0A 00 00 14 00"), "too_short"),  # 9 bytes
        (hexbytes("80 00 02 00 0A 00 00 14 00 01"), "no_command_code"),
        (hexbytes("80 00 02 00 0A 00 00 14 00 01 01"), "no_command_code"),
        (FIXTURE_A_RESPONSE, "not_a_command"),  # a response is never answered
        (
            request("01 01 82 71 49 00 00 01", header="80 00 02 00 0B 00 00 14 00 01"),
            "destination_mismatch",
        ),
        (
            request("01 01 82 71 49 00 00 01", header="80 00 02 00 0A 01 00 14 00 01"),
            "destination_mismatch",
        ),
        (
            request("01 01 82 71 49 00 00 01", header="80 00 02 00 FF 00 00 14 00 01"),
            "destination_mismatch",
        ),
    ],
)
def test_unattributable_datagrams_are_not_answered(datagram, reason):
    outcome = handle(datagram)
    assert outcome.response is None
    assert outcome.ignored == reason


def test_no_response_requested_is_processed_but_not_answered():
    outcome = handle(request("01 01 82 71 49 00 00 02", header="81 00 02 00 0A 00 00 14 00 01"))
    assert outcome.response is None
    assert outcome.ignored == "no_response_requested"
    assert outcome.end_code == 0 and outcome.read == DmRead(29001, 2)


def test_memory_returning_the_wrong_number_of_words_is_a_bug():
    with pytest.raises(ValueError):
        handle_datagram(FIXTURE_A_REQUEST, PLC, Limits(), lambda start, count: [0])


def test_header_round_trip_and_flags():
    header = parse_header(FIXTURE_A_REQUEST)
    assert header == Header(0x80, 0x00, 0x02, FinsAddress(0, 10, 0), FinsAddress(0, 20, 0), 0x01)
    assert encode_header(header) == FIXTURE_A_REQUEST[:10]
    assert not header.is_response and header.wants_response
    assert parse_header(FIXTURE_A_RESPONSE).is_response
    with pytest.raises(FrameError):
        parse_header(FIXTURE_A_REQUEST[:9])


@pytest.mark.parametrize(
    ("first", "last", "expected"),
    [
        (29001, 29001, True),
        (29002, 29010, True),
        (29000, 29000, False),
        (29003, 29003, False),
        (0, 29000, False),
        (0, 29001, True),
    ],
)
def test_dm_read_overlap(first, last, expected):
    assert DmRead(29001, 2).overlaps(first, last) is expected
    assert DmRead(29001, 0).overlaps(0, 65535) is False
