"""The deterministic filler model: register map, word orders, bits, script over ticks."""

import struct

from slmp_simulator import model
from slmp_simulator.model import FillerModel, f32_words, u32_words


def u32(words: dict[int, int], address: int, high_word_first: bool) -> int:
    first, second = words[address], words[address + 1]
    high, low = (first, second) if high_word_first else (second, first)
    return high << 16 | low


def f32(words: dict[int, int], address: int, high_word_first: bool) -> float:
    return struct.unpack("<f", struct.pack("<I", u32(words, address, high_word_first)))[0]


def test_initial_registers():
    words = FillerModel().registers()
    assert words[100] == model.STATE_RUNNING
    assert words[101] == 0xFF83  # -125 -> -12.5 degC
    assert u32(words, 102, high_word_first=False) == 100_000
    assert words[102] == 0x86A0 and words[103] == 0x0001  # low word at the lower address
    assert f32(words, 104, high_word_first=False) == 500.25
    assert words[200] == 0x0001  # running, no alarm
    assert u32(words, 300, high_word_first=True) == 0xFFFF_F254  # -3500
    assert words[300] == 0xFFFF and words[301] == 0xF254
    assert f32(words, 302, high_word_first=True) == 2.5
    assert words[302] == 0x4020 and words[303] == 0x0000
    assert words[400] == 0


def test_script_runs_stops_and_alarms():
    filler = FillerModel()
    states = []
    for _ in range(model.CYCLE_TICKS):
        words = filler.registers()
        states.append((words[100], words[200]))
        filler.advance()
    assert states[0] == (model.STATE_RUNNING, 0x0001)
    assert states[49] == (model.STATE_RUNNING, 0x0001)
    assert states[50] == (model.STATE_STOPPED, 0x0000)
    assert states[55] == (model.STATE_STOPPED, 0x8000)
    assert states[59] == (model.STATE_STOPPED, 0x8000)
    assert filler.running()  # the next cycle starts


def test_bottle_count_grows_only_while_running_and_fill_volume_follows():
    filler = FillerModel()
    for _ in range(model.CYCLE_TICKS):
        filler.advance()
    words = filler.registers()
    assert u32(words, 102, high_word_first=False) == 100_000 + 2 * model.RUN_TICKS
    for _ in range(model.RUN_TICKS):
        filler.advance()
    assert f32(filler.registers(), 104, high_word_first=False) == 0.0  # stopped
    assert words[400] == model.CYCLE_TICKS


def test_read_returns_zero_for_unmapped_registers():
    assert FillerModel().read(98, 4) == [0, 0, model.STATE_RUNNING, 0xFF83]


def test_word_helpers():
    assert u32_words(0x12345678, high_word_first=True) == (0x1234, 0x5678)
    assert u32_words(0x12345678, high_word_first=False) == (0x5678, 0x1234)
    assert u32_words(-1, high_word_first=True) == (0xFFFF, 0xFFFF)
    assert f32_words(2.5, high_word_first=True) == (0x4020, 0x0000)
