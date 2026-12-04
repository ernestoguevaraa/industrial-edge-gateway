"""Deterministic D-register model of one simulated bottle filler (Site01/Line02/Filler01).

Every value is a pure function of the tick counter (no randomness, no wall clock), so a given
tick always serves the same registers. The register map is documented in README.md and mirrored
by configs/gateway.slmp.example.yaml. Registers that are not mapped read as 0, as unused D
registers of a real PLC do.
"""

from __future__ import annotations

import struct

# Operating script: RUNNING for RUN_TICKS, then STOPPED for STOP_TICKS, looping forever. The
# alarm bit is set during the last ALARM_TICKS of the stop phase.
RUN_TICKS = 50
STOP_TICKS = 10
CYCLE_TICKS = RUN_TICKS + STOP_TICKS
ALARM_TICKS = 5

STATE_RUNNING = 2
STATE_STOPPED = 1
TEMPERATURE_RAW = -125  # int16, x0.1 degC -> -12.5 degC (chilled product line)
BOTTLE_COUNT_START = 100_000  # 0x0001_86A0: exercises the high word of the uint32
BOTTLES_PER_RUNNING_TICK = 2
FILL_VOLUME_RUNNING_ML = 500.25  # float32, exactly representable
LINE_SPEED_DELTA = -3500  # int32, high word first
NOZZLE_PRESSURE_BAR = 2.5  # float32, high word first

# D register numbers (decimal) of the map.
D_STATE = 100
D_TEMPERATURE = 101
D_BOTTLE_COUNT = 102  # ..103, uint32, low word first
D_FILL_VOLUME = 104  # ..105, float32, low word first
D_FLAGS = 200  # bit 0 running, bit 15 alarm
D_LINE_SPEED_DELTA = 300  # ..301, int32, high word first
D_NOZZLE_PRESSURE = 302  # ..303, float32, high word first
D_HEARTBEAT = 400  # uint16, tick counter (wraps)


def to_u16(value: int) -> int:
    """Two's complement of a signed 16-bit value as a register value."""
    if not -0x8000 <= value <= 0xFFFF:
        raise ValueError(f"{value} does not fit in 16 bits")
    return value & 0xFFFF


def u32_words(value: int, high_word_first: bool) -> tuple[int, int]:
    """A 32-bit value (unsigned, or signed two's complement) as two D words."""
    if not -0x8000_0000 <= value <= 0xFFFF_FFFF:
        raise ValueError(f"{value} does not fit in 32 bits")
    raw = value & 0xFFFF_FFFF
    high, low = raw >> 16, raw & 0xFFFF
    return (high, low) if high_word_first else (low, high)


def f32_words(value: float, high_word_first: bool) -> tuple[int, int]:
    """An IEEE 754 binary32 value as two D words."""
    (raw,) = struct.unpack("<I", struct.pack("<f", value))
    return u32_words(raw, high_word_first)


class FillerModel:
    """The simulated PLC data. advance() moves one tick; registers() maps D number -> word."""

    def __init__(self) -> None:
        self._tick = 0
        self._bottles = 0

    @property
    def tick(self) -> int:
        return self._tick

    def running(self) -> bool:
        return self._tick % CYCLE_TICKS < RUN_TICKS

    def alarm(self) -> bool:
        return self._tick % CYCLE_TICKS >= CYCLE_TICKS - ALARM_TICKS

    def advance(self) -> None:
        if self.running():
            self._bottles += BOTTLES_PER_RUNNING_TICK
        self._tick += 1

    def registers(self) -> dict[int, int]:
        running = self.running()
        flags = (1 if running else 0) | (0x8000 if self.alarm() else 0)
        words: dict[int, int] = {
            D_STATE: STATE_RUNNING if running else STATE_STOPPED,
            D_TEMPERATURE: to_u16(TEMPERATURE_RAW),
            D_FLAGS: flags,
            D_HEARTBEAT: self._tick % 0x1_0000,
        }
        pairs = (
            (D_BOTTLE_COUNT, u32_words(BOTTLE_COUNT_START + self._bottles, high_word_first=False)),
            (D_FILL_VOLUME, f32_words(FILL_VOLUME_RUNNING_ML if running else 0.0, False)),
            (D_LINE_SPEED_DELTA, u32_words(LINE_SPEED_DELTA, high_word_first=True)),
            (D_NOZZLE_PRESSURE, f32_words(NOZZLE_PRESSURE_BAR, high_word_first=True)),
        )
        for address, (first, second) in pairs:
            words[address] = first
            words[address + 1] = second
        return words

    def read(self, start: int, count: int) -> list[int]:
        """D[start]..D[start + count - 1]; unmapped registers are 0."""
        words = self.registers()
        return [words.get(address, 0) for address in range(start, start + count)]
