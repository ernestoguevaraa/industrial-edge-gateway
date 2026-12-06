"""FINS/UDP framing and request handling for Memory Area Read of DM words (pure, no I/O).

Implements what a CJ2 CPU's built-in Ethernet port does for the read-only subset the gateway
uses (docs/references/omron-fins/): Memory Area Read (01 01) of the DM word area (0x82). The
simulator is read-only: every other command, including Memory Area Write (01 02), is answered
with a "not supported" end code and never changes memory.

Response form (FINS_UDP_PROTOCOL.md): ICF 0xC0, RSV 0x00, GCT 0x02, the request's source
address as destination, the request's destination address as source, the request's SID, the
command echo, the two-byte end code, then the DM words (big-endian).

The nonzero end codes below are this simulator's conventions, chosen after the W342 end-code
groups (section 5-1-3). They are not a claim about a particular CPU or firmware; the gateway
deliberately does not interpret end codes, it only reports them.
"""

from __future__ import annotations

from collections.abc import Callable, Sequence
from dataclasses import dataclass

HEADER_SIZE = 10
RESPONSE_PREFIX_SIZE = 14  # header + command echo (2) + end code (2)
DM_READ_PARAMETERS_SIZE = 6  # area (1) + start word (2) + bit (1) + count (2)

ICF_RESPONSE_BIT = 0x40  # set in responses
ICF_NO_RESPONSE_BIT = 0x01  # set in commands that do not want a response
RESPONSE_ICF = 0xC0
RESPONSE_GCT = 0x02

MEMORY_AREA_READ = 0x0101
DM_WORD_AREA = 0x82

END_NORMAL = 0x0000
END_UNSUPPORTED_COMMAND = 0x0401  # any command but 01 01 (writes included)
END_COMMAND_TOO_LONG = 0x1001
END_COMMAND_TOO_SHORT = 0x1002
END_AREA_NOT_SUPPORTED = 0x1101  # a memory area other than DM words
END_ADDRESS_OUT_OF_RANGE = 0x1103  # first word outside the DM area
END_RANGE_EXCEEDED = 0x1104  # last word outside the DM area
END_RESPONSE_TOO_LONG = 0x110B  # more words than one read may return
END_PARAMETER_ERROR = 0x110C  # bit position not 00 for a word area


class FrameError(ValueError):
    """The datagram is too short to hold a FINS header."""


@dataclass(frozen=True)
class FinsAddress:
    network: int
    node: int
    unit: int


@dataclass(frozen=True)
class Header:
    icf: int
    rsv: int
    gct: int
    destination: FinsAddress
    source: FinsAddress
    sid: int

    @property
    def is_response(self) -> bool:
        return bool(self.icf & ICF_RESPONSE_BIT)

    @property
    def wants_response(self) -> bool:
        return not self.icf & ICF_NO_RESPONSE_BIT


@dataclass(frozen=True)
class Limits:
    dm_area_words: int = 32_768
    max_words_per_read: int = 999


@dataclass(frozen=True)
class DmRead:
    """A Memory Area Read request for DM words [start, start + count)."""

    start: int
    count: int

    def overlaps(self, first: int, last: int) -> bool:
        """True if the request touches at least one word of D`first`..D`last` (inclusive)."""
        return self.count > 0 and self.start <= last and first <= self.start + self.count - 1


@dataclass(frozen=True)
class Outcome:
    """What the PLC does with one datagram.

    `response` is None when nothing is sent back; `ignored` then names the reason (a PLC does
    not answer datagrams it cannot attribute). `read` is set for every well-formed DM read,
    whatever its end code.
    """

    response: bytes | None
    header: Header | None = None
    command: int | None = None
    end_code: int | None = None
    read: DmRead | None = None
    ignored: str | None = None


ReadWords = Callable[[int, int], Sequence[int]]


def parse_header(data: bytes) -> Header:
    if len(data) < HEADER_SIZE:
        raise FrameError(f"a FINS header needs {HEADER_SIZE} bytes, got {len(data)}")
    return Header(
        icf=data[0],
        rsv=data[1],
        gct=data[2],
        destination=FinsAddress(data[3], data[4], data[5]),
        source=FinsAddress(data[6], data[7], data[8]),
        sid=data[9],
    )


def encode_header(header: Header) -> bytes:
    return bytes(
        (
            header.icf,
            header.rsv,
            header.gct,
            header.destination.network,
            header.destination.node,
            header.destination.unit,
            header.source.network,
            header.source.node,
            header.source.unit,
            header.sid,
        )
    )


def response_header(request: Header) -> Header:
    """The header of the response to `request`: addresses swapped, same SID."""
    return Header(
        icf=RESPONSE_ICF,
        rsv=0x00,
        gct=RESPONSE_GCT,
        destination=request.source,
        source=request.destination,
        sid=request.sid,
    )


def build_response(request: Header, command: int, end_code: int, data: bytes = b"") -> bytes:
    return (
        encode_header(response_header(request))
        + command.to_bytes(2, "big")
        + end_code.to_bytes(2, "big")
        + data
    )


def addressed_to(header: Header, plc: FinsAddress) -> bool:
    """True if `header` addresses the PLC (network 0 is the local network)."""
    return (
        header.destination.network in (0, plc.network)
        and header.destination.node == plc.node
        and header.destination.unit == plc.unit
    )


def _dm_read(request: Header, parameters: bytes, limits: Limits, read_words: ReadWords) -> Outcome:
    def answer(end_code: int, data: bytes = b"", read: DmRead | None = None) -> Outcome:
        return Outcome(
            response=build_response(request, MEMORY_AREA_READ, end_code, data),
            header=request,
            command=MEMORY_AREA_READ,
            end_code=end_code,
            read=read,
        )

    if len(parameters) < DM_READ_PARAMETERS_SIZE:
        return answer(END_COMMAND_TOO_SHORT)
    if len(parameters) > DM_READ_PARAMETERS_SIZE:
        return answer(END_COMMAND_TOO_LONG)
    area, bit = parameters[0], parameters[3]
    read = DmRead(
        start=int.from_bytes(parameters[1:3], "big"), count=int.from_bytes(parameters[4:6], "big")
    )
    if area != DM_WORD_AREA:
        return answer(END_AREA_NOT_SUPPORTED)
    if bit != 0:
        return answer(END_PARAMETER_ERROR, read=read)
    if read.count > limits.max_words_per_read:
        return answer(END_RESPONSE_TOO_LONG, read=read)
    if read.start >= limits.dm_area_words:
        return answer(END_ADDRESS_OUT_OF_RANGE, read=read)
    if read.start + read.count > limits.dm_area_words:
        return answer(END_RANGE_EXCEEDED, read=read)
    # A zero count is a normal completion without data; the gateway never sends one.
    words = read_words(read.start, read.count)
    if len(words) != read.count:
        raise ValueError(f"memory returned {len(words)} words for a {read.count}-word read")
    data = b"".join(word.to_bytes(2, "big") for word in words)
    return answer(END_NORMAL, data, read)


def handle_datagram(
    datagram: bytes, plc: FinsAddress, limits: Limits, read_words: ReadWords
) -> Outcome:
    """The PLC's reaction to one received UDP payload."""
    try:
        request = parse_header(datagram)
    except FrameError:
        return Outcome(response=None, ignored="too_short")
    if request.is_response:
        return Outcome(response=None, header=request, ignored="not_a_command")
    if not addressed_to(request, plc):
        return Outcome(response=None, header=request, ignored="destination_mismatch")
    if len(datagram) < HEADER_SIZE + 2:
        return Outcome(response=None, header=request, ignored="no_command_code")
    command = int.from_bytes(datagram[HEADER_SIZE : HEADER_SIZE + 2], "big")
    if command == MEMORY_AREA_READ:
        outcome = _dm_read(request, datagram[HEADER_SIZE + 2 :], limits, read_words)
    else:
        outcome = Outcome(
            response=build_response(request, command, END_UNSUPPORTED_COMMAND),
            header=request,
            command=command,
            end_code=END_UNSUPPORTED_COMMAND,
        )
    if not request.wants_response:
        return Outcome(
            response=None,
            header=request,
            command=outcome.command,
            end_code=outcome.end_code,
            read=outcome.read,
            ignored="no_response_requested",
        )
    return outcome
