"""Fault scenarios: parsing, validation, selectors and response transformations (no I/O)."""

import json
from pathlib import Path

import pytest

from fins_simulator.protocol import DmRead
from fins_simulator.scenario import (
    FAULT_TYPES,
    FaultInjector,
    Scenario,
    ScenarioError,
    Transmission,
    load_scenario,
    parse_scenario,
)

SCENARIOS = Path(__file__).resolve().parents[1] / "scenarios"
RESPONSE = bytes.fromhex("C0 00 02 00 14 00 00 0A 00 01 01 01 00 00 12 34 AB CD")  # fixture A
READ = DmRead(29001, 2)


class FakeClock:
    def __init__(self) -> None:
        self.now = 100.0

    def __call__(self) -> float:
        return self.now


def injector(*rules: dict, clock=None) -> FaultInjector:
    scenario = parse_scenario({"faults": list(rules)})
    return FaultInjector(scenario.faults, clock or FakeClock())


def apply(rule: dict) -> list[Transmission]:
    return injector(rule).apply(20, READ, RESPONSE)[1]


def only(transmissions: list[Transmission]) -> bytes:
    assert len(transmissions) == 1
    return transmissions[0].data


# ---- Transformations ----------------------------------------------------------------------------


def test_no_rule_sends_the_normal_response():
    rule, transmissions = FaultInjector(()).apply(20, READ, RESPONSE)
    assert rule is None and transmissions == [Transmission(RESPONSE)]


def test_drop_sends_nothing():
    assert apply({"type": "drop"}) == []


def test_delay_sends_the_unchanged_response_late():
    assert apply({"type": "delay", "delay_ms": 750}) == [Transmission(RESPONSE, 0.75)]


def test_duplicate_sends_copies_at_the_interval():
    assert apply({"type": "duplicate"}) == [Transmission(RESPONSE), Transmission(RESPONSE)]
    assert apply({"type": "duplicate", "copies": 3, "interval_ms": 200, "delay_ms": 100}) == [
        Transmission(RESPONSE, 0.1),
        Transmission(RESPONSE, 0.3),
        Transmission(RESPONSE, 0.5),
    ]


def test_end_code_keeps_the_header_and_echo_and_drops_the_data():
    data = only(apply({"type": "end_code", "end_code": "0x1103"}))
    assert data == bytes.fromhex("C0 00 02 00 14 00 00 0A 00 01 01 01 11 03")
    assert only(apply({"type": "end_code", "end_code": 0x0040})).endswith(b"\x00\x40")


def test_wrong_sid_wrong_route_wrong_command_and_not_response_change_one_field():
    assert only(apply({"type": "wrong_sid"})) == RESPONSE[:9] + b"\x02" + RESPONSE[10:]
    assert only(apply({"type": "wrong_route"})) == RESPONSE[:4] + b"\x15" + RESPONSE[5:]
    assert only(apply({"type": "wrong_command"})) == RESPONSE[:10] + b"\x05\x01" + RESPONSE[12:]
    assert only(apply({"type": "wrong_command", "command": "0x0102"}))[10:12] == b"\x01\x02"
    assert only(apply({"type": "not_response"})) == b"\x80" + RESPONSE[1:]


def test_wrong_sid_and_route_wrap_within_their_ranges():
    response = bytearray(RESPONSE)
    response[9], response[4] = 0xFF, 254
    rules = injector({"type": "wrong_sid", "count": 1}, {"type": "wrong_route"})
    assert only(rules.apply(20, READ, bytes(response))[1])[9] == 0x00
    assert only(rules.apply(20, READ, bytes(response))[1])[4] == 1


def test_truncate_and_trailing():
    assert only(apply({"type": "truncate"})) == RESPONSE[:-2]
    assert only(apply({"type": "truncate", "length": 13})) == RESPONSE[:13]
    assert only(apply({"type": "truncate", "length": 0})) == b""
    assert only(apply({"type": "trailing"})) == RESPONSE + b"\x00\x00"
    assert only(apply({"type": "trailing", "extra_bytes": 5})) == RESPONSE + bytes(5)


def test_wrong_sender_uses_the_alternate_socket():
    assert apply({"type": "wrong_sender", "delay_ms": 5}) == [Transmission(RESPONSE, 0.005, True)]


def test_every_type_accepts_delay_except_drop():
    for kind in FAULT_TYPES:
        rule = {"type": kind, "delay_ms": 10}
        if kind == "end_code":
            rule["end_code"] = 1
        if kind == "drop":
            with pytest.raises(ScenarioError, match="unknown key"):
                parse_scenario({"faults": [rule]})
        else:
            assert all(t.delay_s >= 0.01 for t in apply(rule)), kind


# ---- Selectors ----------------------------------------------------------------------------------


def pattern(rules: FaultInjector, requests: int, read: DmRead | None = READ, node: int = 20) -> str:
    """'x' where a fault applied, '.' where the normal response went out."""
    return "".join("x" if rules.apply(node, read, RESPONSE)[0] else "." for _ in range(requests))


def test_every_skip_and_count():
    assert pattern(injector({"type": "drop", "every": 3}), 9) == "..x..x..x"
    assert pattern(injector({"type": "drop", "skip": 2}), 5) == "..xxx"
    assert pattern(injector({"type": "drop", "count": 2}), 5) == "xx..."
    assert pattern(injector({"type": "drop", "skip": 1, "every": 2, "count": 2}), 8) == "..x.x..."


def applied_rules(rules: FaultInjector, requests: int) -> list[str]:
    """The name of the rule applied to each request ('-' for none)."""
    names = []
    for _ in range(requests):
        rule = rules.apply(20, READ, RESPONSE)[0]
        names.append(rule.name if rule else "-")
    return names


def test_first_applying_rule_wins_and_seen_requests_fall_through():
    rules = injector({"name": "a", "type": "drop", "every": 2}, {"name": "b", "type": "wrong_sid"})
    assert applied_rules(rules, 4) == ["b", "a", "b", "a"]
    assert rules.applied() == {"a": 2, "b": 2}


def test_sequential_rules_with_counts_run_one_after_another():
    rules = injector(
        {"name": "a", "type": "drop", "count": 2}, {"name": "b", "type": "wrong_sid", "count": 1}
    )
    assert applied_rules(rules, 4) == ["a", "a", "b", "-"]


def test_dm_range_selects_overlapping_reads_only():
    rules = injector({"type": "drop", "dm_start": 29010, "dm_end": 29013})
    assert rules.apply(20, DmRead(29001, 8), RESPONSE)[0] is None
    assert rules.apply(20, DmRead(29001, 10), RESPONSE)[0] is not None  # reaches D29010
    assert rules.apply(20, DmRead(29013, 1), RESPONSE)[0] is not None
    assert rules.apply(20, DmRead(29014, 5), RESPONSE)[0] is None
    assert rules.apply(20, None, RESPONSE)[0] is None  # not a DM read
    single = injector({"type": "drop", "dm_start": 29005})
    assert single.apply(20, DmRead(29005, 1), RESPONSE)[0] is not None
    assert single.apply(20, DmRead(29006, 1), RESPONSE)[0] is None


def test_counters_only_advance_for_seen_requests():
    rules = injector({"type": "drop", "dm_start": 100, "every": 2})
    outside, inside = DmRead(0, 1), DmRead(100, 1)
    sequence = [
        rules.apply(20, read, RESPONSE)[0] is not None
        for read in (outside, inside, outside, outside, inside)
    ]
    assert sequence == [False, False, False, False, True]


def test_source_node_filter():
    rules = injector({"type": "drop", "source_node": 20})
    assert pattern(rules, 1, node=20) == "x"
    assert pattern(rules, 1, node=254) == "."


def test_time_window_is_relative_to_activation():
    clock = FakeClock()
    rules = injector({"type": "drop", "after_s": 10, "until_s": 20}, clock=clock)
    timeline = []
    for offset in (0, 9.99, 10, 15, 19.99, 20, 30):
        clock.now = 100.0 + offset
        timeline.append(pattern(rules, 1))
    assert "".join(timeline) == "..xxx.."


# ---- Parsing and validation ---------------------------------------------------------------------


def test_full_scenario():
    scenario = parse_scenario(
        {
            "description": "everything",
            "freeze": True,
            "memory": {"29005": ["0x0000", "0x7FC0"], "D100": 7, "d200": [1, 2, 3]},
            "faults": [
                {
                    "name": "late",
                    "type": "delay",
                    "delay_ms": 800,
                    "dm_start": 29001,
                    "dm_end": 29008,
                    "source_node": 20,
                    "skip": 1,
                    "every": 2,
                    "count": 3,
                    "after_s": 0.5,
                    "until_s": 60,
                }
            ],
        }
    )
    assert scenario.description == "everything" and scenario.freeze
    assert dict(scenario.memory) == {29005: 0, 29006: 0x7FC0, 100: 7, 200: 1, 201: 2, 202: 3}
    (rule,) = scenario.faults
    assert (rule.name, rule.type, rule.delay_ms) == ("late", "delay", 800)
    selector = rule.selector
    assert (selector.dm_start, selector.dm_end, selector.source_node) == (29001, 29008, 20)
    assert (selector.skip, selector.every, selector.count) == (1, 2, 3)
    assert (selector.after_s, selector.until_s) == (0.5, 60.0)


def test_empty_scenario_and_default_rule_names():
    assert parse_scenario({}) == Scenario()
    names = [
        rule.name
        for rule in parse_scenario({"faults": [{"type": "drop"}, {"type": "wrong_sid"}]}).faults
    ]
    assert names == ["rule0", "rule1"]


@pytest.mark.parametrize(
    ("document", "message"),
    [
        ([], "expected an object"),
        ({"fault": []}, "unknown key"),
        ({"description": 5}, "description"),
        ({"freeze": "yes"}, "freeze"),
        ({"faults": {}}, "expected a list"),
        ({"faults": ["drop"]}, r"faults\[0\]: expected an object"),
        ({"faults": [{}]}, r"faults\[0\].type"),
        ({"faults": [{"type": "explode"}]}, "must be one of"),
        ({"faults": [{"type": "drop", "every": 0}]}, "every"),
        ({"faults": [{"type": "drop", "every": True}]}, "every"),
        ({"faults": [{"type": "drop", "count": 0}]}, "count"),
        ({"faults": [{"type": "drop", "skip": -1}]}, "skip"),
        ({"faults": [{"type": "drop", "skip": 1.5}]}, "skip"),
        ({"faults": [{"type": "drop", "dm_end": 5}]}, "requires dm_start"),
        ({"faults": [{"type": "drop", "dm_start": 5, "dm_end": 4}]}, "below dm_start"),
        ({"faults": [{"type": "drop", "dm_start": 65536}]}, "dm_start"),
        ({"faults": [{"type": "drop", "source_node": 256}]}, "source_node"),
        ({"faults": [{"type": "drop", "after_s": -1}]}, "after_s"),
        ({"faults": [{"type": "drop", "after_s": "soon"}]}, "after_s"),
        ({"faults": [{"type": "drop", "after_s": 5, "until_s": 5}]}, "until_s"),
        ({"faults": [{"type": "drop", "delay_ms": 5}]}, "unknown key"),
        ({"faults": [{"type": "drop", "end_code": 1}]}, "unknown key"),
        ({"faults": [{"type": "delay"}]}, "delay_ms: required"),
        ({"faults": [{"type": "delay", "delay_ms": 0}]}, "delay_ms"),
        ({"faults": [{"type": "delay", "delay_ms": 60001}]}, "delay_ms"),
        ({"faults": [{"type": "duplicate", "copies": 1}]}, "copies"),
        ({"faults": [{"type": "end_code"}]}, "end_code: required"),
        ({"faults": [{"type": "end_code", "end_code": 0}]}, "end_code"),
        ({"faults": [{"type": "end_code", "end_code": "0x10000"}]}, "end_code"),
        ({"faults": [{"type": "end_code", "end_code": "1103"}]}, "0x"),
        ({"faults": [{"type": "end_code", "end_code": "0xZZ"}]}, "hexadecimal"),
        ({"faults": [{"type": "wrong_command", "command": "0x0101"}]}, "differ"),
        ({"faults": [{"type": "truncate", "length": -1}]}, "length"),
        ({"faults": [{"type": "trailing", "extra_bytes": 0}]}, "extra_bytes"),
        ({"faults": [{"type": "drop", "name": ""}]}, "name"),
        (
            {
                "faults": [
                    {"type": "drop", "name": "x"},
                    {"type": "delay", "delay_ms": 1, "name": "x"},
                ]
            },
            "duplicate rule name",
        ),
        ({"memory": []}, "memory: expected an object"),
        ({"memory": {"DM5": 1}}, "decimal DM word numbers"),
        ({"memory": {"-1": 1}}, "decimal DM word numbers"),
        ({"memory": {"70000": 1}}, "0..65535"),
        ({"memory": {"5": []}}, "non-empty list"),
        ({"memory": {"5": 65536}}, "0..65535"),
        ({"memory": {"5": "12"}}, "0x"),
        ({"memory": {"65535": [1, 2]}}, "past D65535"),
        ({"memory": {"5": [1, 2], "6": 3}}, "more than once"),
    ],
)
def test_rejects_invalid_scenarios(document, message):
    with pytest.raises(ScenarioError, match=message):
        parse_scenario(document)


def test_load_reports_the_path(tmp_path):
    missing = tmp_path / "missing.json"
    with pytest.raises(ScenarioError, match=r"missing\.json: cannot read"):
        load_scenario(missing)
    broken = tmp_path / "broken.json"
    broken.write_text("{", encoding="utf-8")
    with pytest.raises(ScenarioError, match=r"broken\.json: invalid JSON"):
        load_scenario(broken)
    invalid = tmp_path / "invalid.json"
    invalid.write_text(json.dumps({"faults": [{"type": "drop", "every": 0}]}), encoding="utf-8")
    with pytest.raises(ScenarioError, match=r"invalid\.json: faults\[0\].every"):
        load_scenario(invalid)


def test_example_scenarios_are_valid_and_described():
    files = sorted(SCENARIOS.glob("*.json"))
    assert {path.stem for path in files} >= {
        "none",
        "lossy-network",
        "plc-offline",
        "end-codes",
        "malformed",
        "misrouted",
        "bad-values",
        "frozen",
    }
    for path in files:
        assert load_scenario(path).description, path.name


def test_example_scenarios_are_documented_in_the_readme():
    readme = (SCENARIOS.parent / "README.md").read_text(encoding="utf-8")
    for path in SCENARIOS.glob("*.json"):
        assert f"`{path.name}`" in readme, path.name
