"""What the gateway's FINS client will make of the simulator's responses.

`classify` mirrors the acceptance rules of the gateway's classify_dm_read_response()
(gateway/src/fins/fins_frame.cpp, docs/MVP4_FINS_DESIGN.md §3), in the same order, so the
"Gateway" column of the README's fault table is checked here without building the gateway. The
process-level test (scripts/fins/process-integration-test.sh) checks it against the real client.
"""

import pytest

from fins_simulator.protocol import FinsAddress, Limits, handle_datagram
from fins_simulator.scenario import FaultInjector, parse_scenario

PLC = FinsAddress(0, 10, 0)
GATEWAY = FinsAddress(0, 20, 0)
SID = 0x2A


def classify(datagram: bytes, count: int, sid: int = SID) -> tuple[str, str]:
    """(disposition, issue) as the gateway reports them."""
    if len(datagram) < 10:
        return "foreign", "too_short_for_header"
    if not datagram[0] & 0x40:
        return "foreign", "not_a_response"
    if (FinsAddress(*datagram[3:6]), FinsAddress(*datagram[6:9])) != (GATEWAY, PLC):
        return "foreign", "route_mismatch"
    if datagram[9] != sid:
        return "foreign", "sid_mismatch"
    if len(datagram) < 12:
        return "malformed", "truncated"
    if datagram[10:12] != b"\x01\x01":
        return "foreign", "command_mismatch"
    if len(datagram) < 14:
        return "malformed", "truncated"
    if datagram[12:14] != b"\x00\x00":
        return "end_code_error", f"fins_end_code_0x{datagram[12:14].hex().upper()}"
    if len(datagram) != 14 + 2 * count:
        return "malformed", "length_mismatch"
    return "accepted", "none"


def gateway_request(start: int, count: int, sid: int = SID) -> bytes:
    """The gateway's request bytes (docs/MVP4_FINS_DESIGN.md §2), written out independently."""
    return bytes(
        [
            0x80,
            0x00,
            0x02,
            0,
            10,
            0,
            0,
            20,
            0,
            sid,
            0x01,
            0x01,
            0x82,
            start >> 8,
            start & 0xFF,
            0x00,
            count >> 8,
            count & 0xFF,
        ]
    )


def respond(rule: dict | None, start: int = 29001, count: int = 8):
    """The datagrams the simulator sends for one gateway request under `rule`."""
    outcome = handle_datagram(
        gateway_request(start, count), PLC, Limits(), lambda first, n: [0x1234] * n
    )
    assert outcome.response is not None
    faults = parse_scenario({"faults": [rule] if rule else []}).faults
    return FaultInjector(faults).apply(GATEWAY.node, outcome.read, outcome.response)[1]


def test_normal_responses_are_accepted_for_every_read_size():
    for count in (1, 2, 8, 999):
        (transmission,) = respond(None, start=0, count=count)
        assert classify(transmission.data, count) == ("accepted", "none")


def test_every_sid_is_echoed():
    for sid in (0x01, 0x7F, 0xFF):
        outcome = handle_datagram(
            gateway_request(29001, 1, sid), PLC, Limits(), lambda s, n: [0] * n
        )
        assert classify(outcome.response, 1, sid) == ("accepted", "none")


def test_invalid_reads_are_reported_as_end_codes():
    outcome = handle_datagram(gateway_request(32767, 2), PLC, Limits(), lambda s, n: [0] * n)
    assert classify(outcome.response, 2) == ("end_code_error", "fins_end_code_0x1104")


@pytest.mark.parametrize(
    ("rule", "expected"),
    [
        ({"type": "end_code", "end_code": "0x1103"}, ("end_code_error", "fins_end_code_0x1103")),
        ({"type": "wrong_sid"}, ("foreign", "sid_mismatch")),
        ({"type": "wrong_route"}, ("foreign", "route_mismatch")),
        ({"type": "wrong_command"}, ("foreign", "command_mismatch")),
        ({"type": "not_response"}, ("foreign", "not_a_response")),
        ({"type": "truncate"}, ("malformed", "length_mismatch")),
        ({"type": "truncate", "length": 13}, ("malformed", "truncated")),
        ({"type": "truncate", "length": 11}, ("malformed", "truncated")),
        ({"type": "truncate", "length": 9}, ("foreign", "too_short_for_header")),
        ({"type": "trailing"}, ("malformed", "length_mismatch")),
        ({"type": "delay", "delay_ms": 800}, ("accepted", "none")),  # only its timing differs
        ({"type": "wrong_sender"}, ("accepted", "none")),  # rejected by the sender check instead
    ],
)
def test_faults_produce_the_documented_gateway_classification(rule, expected):
    (transmission,) = respond(rule)
    assert classify(transmission.data, 8) == expected


def test_drop_sends_nothing_and_duplicate_sends_identical_acceptable_copies():
    assert respond({"type": "drop"}) == []
    copies = respond({"type": "duplicate", "copies": 3})
    assert len(copies) == 3 and len({copy.data for copy in copies}) == 1
    assert classify(copies[0].data, 8) == ("accepted", "none")


def test_wrong_sender_is_the_only_fault_using_the_other_socket():
    assert respond({"type": "wrong_sender"})[0].alternate_sender
    for kind in ("delay", "duplicate", "end_code", "wrong_sid", "truncate"):
        rule = {"type": kind, "delay_ms": 1} | ({"end_code": 1} if kind == "end_code" else {})
        assert not any(t.alternate_sender for t in respond(rule)), kind
