"""The DM model: documented values, encodings, script and determinism."""

import struct

import pytest

from fins_simulator import model
from fins_simulator.model import PressModel, f32_words, to_u16, u32_words

# DM words of the documented register map, in address order.
MAPPED = (29001, 29002, 29003, 29004, 29005, 29006, 29007, 29008, 29010, 29011, 29012, 29013)


def at_tick(tick: int) -> PressModel:
    press = PressModel()
    for _ in range(tick):
        press.advance()
    return press


def dm(words: dict[int, int], address: int) -> int:
    return words.get(address, 0)


def u32(words, address: int, high_word_first: bool) -> int:
    first, second = dm(words, address), dm(words, address + 1)
    high, low = (first, second) if high_word_first else (second, first)
    return (high << 16) | low


def i32(words, address: int, high_word_first: bool) -> int:
    (value,) = struct.unpack(">i", struct.pack(">I", u32(words, address, high_word_first)))
    return value


def f32(words, address: int, high_word_first: bool) -> float:
    (value,) = struct.unpack(">f", struct.pack(">I", u32(words, address, high_word_first)))
    return value


def i16(words, address: int) -> int:
    (value,) = struct.unpack(">h", struct.pack(">H", dm(words, address)))
    return value


def test_encodings():
    assert to_u16(-8) == 0xFFF8
    assert u32_words(65_530, high_word_first=False) == (0xFFFA, 0x0000)
    assert u32_words(65_536, high_word_first=False) == (0x0000, 0x0001)
    assert u32_words(-120_000, high_word_first=True) == (0xFFFE, 0x2B40)
    assert f32_words(7.75, high_word_first=True) == (0x40F8, 0x0000)
    assert f32_words(2.5, high_word_first=False) == (0x0000, 0x4020)


@pytest.mark.parametrize("bad", [-0x8001, 0x1_0000])
def test_to_u16_rejects_values_outside_16_bits(bad):
    with pytest.raises(ValueError):
        to_u16(bad)


@pytest.mark.parametrize("bad", [-0x8000_0001, 0x1_0000_0000])
def test_u32_words_rejects_values_outside_32_bits(bad):
    with pytest.raises(ValueError):
        u32_words(bad, high_word_first=True)


def test_tick_zero_serves_the_documented_words():
    # README.md, "Register map": D29001..D29013 at tick 0.
    words = at_tick(0).words()
    assert [dm(words, address) for address in range(29001, 29014)] == [
        1,
        1500,
        0xFFFA,
        0x0000,
        0x0000,
        0x4020,
        0xFFFE,
        0x2B40,
        0,
        0x0003,
        0,
        0x40F8,
        0x0000,
    ]


def test_only_the_documented_words_are_mapped():
    assert tuple(sorted(at_tick(0).words())) == MAPPED
    assert 29009 not in at_tick(0).words()


def test_every_word_is_a_16_bit_value_over_a_full_cycle():
    press = PressModel()
    for _ in range(2 * model.CYCLE_TICKS):
        assert all(0 <= word <= 0xFFFF for word in press.words().values())
        press.advance()


def test_state_cycle_running_alarm_idle():
    states = [at_tick(n).state() for n in range(model.CYCLE_TICKS + 1)]
    assert states[:50] == [model.STATE_RUNNING] * 50
    assert states[50:55] == [model.STATE_ALARM] * 5
    assert states[55:60] == [model.STATE_IDLE] * 5
    assert states[60] == model.STATE_RUNNING


def test_status_bits_follow_the_state():
    running, alarm, idle = at_tick(0).words(), at_tick(50).words(), at_tick(57).words()
    assert dm(running, model.STATUS) == 0b0000_0000_0000_0011  # running, door closed
    assert dm(alarm, model.STATUS) == 0b1000_0000_0000_0010  # alarm (bit 15), door closed
    assert dm(idle, model.STATUS) == 0b0000_0000_0000_0010
    assert dm(alarm, model.STATE) == 2 and dm(idle, model.STATE) == 0


def test_pressure_is_a_sawtooth_while_running_and_negative_when_stopped():
    pressures = [i16(at_tick(n).words(), model.PRESSURE) for n in range(12)]
    assert pressures == [1500, 1505, 1510, 1515, 1520, 1525, 1530, 1535, 1540, 1545, 1500, 1505]
    assert i16(at_tick(50).words(), model.PRESSURE) == -8
    assert dm(at_tick(55).words(), model.PRESSURE) == 0xFFF8


def test_production_count_is_low_word_first_and_crosses_the_16_bit_boundary():
    counts = [u32(at_tick(n).words(), model.PRODUCTION_COUNT, False) for n in range(8)]
    assert counts == [65_530, 65_531, 65_532, 65_533, 65_534, 65_535, 65_536, 65_537]
    crossed = at_tick(6).words()
    assert (dm(crossed, 29003), dm(crossed, 29004)) == (0x0000, 0x0001)


def test_production_counts_strokes_only_while_running():
    assert u32(at_tick(50).words(), model.PRODUCTION_COUNT, False) == 65_580
    assert u32(at_tick(60).words(), model.PRODUCTION_COUNT, False) == 65_580  # no strokes stopped
    assert u32(at_tick(61).words(), model.PRODUCTION_COUNT, False) == 65_581


def test_cycle_time_and_motor_power_floats():
    times = [f32(at_tick(n).words(), model.CYCLE_TIME, False) for n in range(5)]
    assert times == [2.5, 2.75, 3.0, 3.25, 2.5]
    assert f32(at_tick(52).words(), model.CYCLE_TIME, False) == 0.0
    assert f32(at_tick(0).words(), model.MOTOR_POWER, True) == 7.75
    assert f32(at_tick(58).words(), model.MOTOR_POWER, True) == 0.0


def test_ram_position_is_a_negative_high_word_first_int32():
    positions = [i32(at_tick(n).words(), model.RAM_POSITION, True) for n in range(9)]
    assert positions == [-120_000 + 2_500 * (n % 8) for n in range(9)]
    assert i32(at_tick(53).words(), model.RAM_POSITION, True) == -120_000


def test_heartbeat_increments_every_tick_and_wraps():
    assert dm(at_tick(3).words(), model.HEARTBEAT) == 3
    press = PressModel()
    for _ in range(0x1_0000):
        press.advance()
    assert dm(press.words(), model.HEARTBEAT) == 0
    assert press.tick == 0x1_0000


def test_identical_models_produce_identical_sequences():
    first, second = PressModel(), PressModel()
    for _ in range(3 * model.CYCLE_TICKS):
        assert first.words() == second.words()
        first.advance()
        second.advance()
