"""Deterministic DM memory model of one simulated hydraulic press (site01.line01.press03).

Every value is a pure function of the tick counter (no randomness, no wall clock), so a given
tick always serves the same DM words. The register map is documented in README.md; its first
words use the addresses and types of configs/gateway.fins.example.yaml, and
configs/gateway.fins.demo.yaml maps all of them.

DM words that the map does not define read as 0, as unused PLC memory does.
"""

from __future__ import annotations

import struct

# Operating script: RUNNING for RUN_TICKS, ALARM for ALARM_TICKS, IDLE for the rest of the
# cycle, looping forever.
RUN_TICKS = 50
ALARM_TICKS = 5
CYCLE_TICKS = 60

# Register map (decimal DM word numbers, D29001 = dm_address 29001).
STATE = 29001  # uint16: 0 idle, 1 running, 2 alarm
PRESSURE = 29002  # int16, x0.1 bar
PRODUCTION_COUNT = 29003  # uint32, low word first (D29003 = bits 15..0)
CYCLE_TIME = 29005  # float32, low word first, s
RAM_POSITION = 29007  # int32, high word first (D29007 = bits 31..16), um
STATUS = 29010  # bit 0 running, bit 1 door_closed, bit 15 alarm
HEARTBEAT = 29011  # uint16, +1 per tick, wraps
MOTOR_POWER = 29012  # float32, high word first, kW

STATE_IDLE, STATE_RUNNING, STATE_ALARM = 0, 1, 2
STATUS_RUNNING_BIT = 0
STATUS_DOOR_CLOSED_BIT = 1
STATUS_ALARM_BIT = 15

# 0x0000_FFFA: the low word wraps into the high word after six strokes, which makes a wrong
# word order visible at once.
PRODUCTION_COUNT_START = 65_530
PRESSURE_RUNNING_BASE_RAW = 1500  # 150.0 bar
PRESSURE_STOPPED_RAW = -8  # -0.8 bar after decompression: exercises the int16 sign
RAM_POSITION_TOP_UM = -120_000  # 0xFFFE_2B40: exercises the int32 sign and both words
MOTOR_POWER_RUNNING_KW = 7.75  # 0x40F8_0000
CYCLE_TIME_BASE_S = 2.5  # 2.5, 2.75, 3.0, 3.25: exactly representable in binary32


def to_u16(value: int) -> int:
    """A 16-bit value (unsigned, or signed two's complement) as a DM word."""
    if not -0x8000 <= value <= 0xFFFF:
        raise ValueError(f"{value} does not fit in 16 bits")
    return value & 0xFFFF


def u32_words(value: int, high_word_first: bool) -> tuple[int, int]:
    """A 32-bit value (unsigned, or signed two's complement) as two consecutive DM words."""
    if not -0x8000_0000 <= value <= 0xFFFF_FFFF:
        raise ValueError(f"{value} does not fit in 32 bits")
    raw = value & 0xFFFF_FFFF
    high, low = raw >> 16, raw & 0xFFFF
    return (high, low) if high_word_first else (low, high)


def f32_words(value: float, high_word_first: bool) -> tuple[int, int]:
    """An IEEE 754 binary32 value as two DM words (big-endian bytes within each word)."""
    (raw,) = struct.unpack(">I", struct.pack(">f", value))
    return u32_words(raw, high_word_first)


class PressModel:
    """The simulated process. advance() moves one tick; words() returns the mapped DM words."""

    def __init__(self) -> None:
        self._tick = 0
        self._strokes = 0

    @property
    def tick(self) -> int:
        return self._tick

    def phase(self) -> int:
        return self._tick % CYCLE_TICKS

    def running(self) -> bool:
        return self.phase() < RUN_TICKS

    def alarm(self) -> bool:
        return RUN_TICKS <= self.phase() < RUN_TICKS + ALARM_TICKS

    def state(self) -> int:
        if self.running():
            return STATE_RUNNING
        return STATE_ALARM if self.alarm() else STATE_IDLE

    def advance(self) -> None:
        if self.running():
            self._strokes += 1  # one press stroke per running tick
        self._tick += 1

    def words(self) -> dict[int, int]:
        """The mapped DM words of the current tick (address -> 16-bit word)."""
        running = self.running()
        n = self._tick
        pressure = PRESSURE_RUNNING_BASE_RAW + 5 * (n % 10) if running else PRESSURE_STOPPED_RAW
        cycle_time = CYCLE_TIME_BASE_S + 0.25 * (n % 4) if running else 0.0
        ram_position = RAM_POSITION_TOP_UM + (2_500 * (n % 8) if running else 0)
        status = (
            (int(running) << STATUS_RUNNING_BIT)
            | (1 << STATUS_DOOR_CLOSED_BIT)
            | (int(self.alarm()) << STATUS_ALARM_BIT)
        )
        motor_power = MOTOR_POWER_RUNNING_KW if running else 0.0
        production_count = (PRODUCTION_COUNT_START + self._strokes) & 0xFFFF_FFFF
        words = {
            STATE: self.state(),
            PRESSURE: to_u16(pressure),
            STATUS: status,
            HEARTBEAT: n % 0x1_0000,
        }
        for address, (first, second) in (
            (PRODUCTION_COUNT, u32_words(production_count, high_word_first=False)),
            (CYCLE_TIME, f32_words(cycle_time, high_word_first=False)),
            (RAM_POSITION, u32_words(ram_position, high_word_first=True)),
            (MOTOR_POWER, f32_words(motor_power, high_word_first=True)),
        ):
            words[address], words[address + 1] = first, second
        return words
