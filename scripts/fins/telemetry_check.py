"""Checks of captured FINS demo telemetry against the simulator's register map.

Reads `mosquitto_sub -v` output ("topic payload" lines) on stdin. Standard library only; used by
scripts/fins/process-integration-test.sh (host Python) and scripts/compose-fins-smoke-test.sh
(inside the fins-simulator container: `python -c "$(<scripts/fins/telemetry_check.py)" ...`).

    validate [--exact]      every payload matches configs/gateway.fins.demo.yaml and
                            fins-simulator/README.md (asset, tag, unit, protocol, quality, null
                            source timestamp, value and JSON type); --exact: the topics are exactly
                            the 10 expected ones
    consistency [--require-crossing]
                            the points of one read are mutually consistent (they come from the same
                            simulator tick), heartbeat and production count never go backwards
                            except when the simulator restarted; --require-crossing: the
                            production count was seen on both sides of 65535/65536
    fresh TOPIC...          every TOPIC has a message in the selected window (exit 1 otherwise)
    silent TOPIC...         no TOPIC has a message in the selected window (exit 1 otherwise)

Window options: --after-line N (ignore the first N lines), --since TIMESTAMP (only messages with
a later edge_timestamp). TOPIC may be a full topic or just the tag. Exit codes: 0 success,
1 check failed, 2 unusable input.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from collections.abc import Callable, Iterable, Sequence
from datetime import datetime
from typing import Any

Message = tuple[int, str, Any]  # (line number, topic, payload dict or raw text)
Read = dict[str, tuple[int, Any]]  # tag -> (line number, value) of one read

ASSET = "site01.line01.press03"
PREFIX = "industrial/site01/line01/press03/"
BLOCK1 = ("state", "pressure", "production_count", "cycle_time", "ram_position")  # D29001..D29008
BLOCK2 = ("running", "door_closed", "alarm", "heartbeat", "motor_power")  # D29010..D29013
PRODUCTION_COUNT_START = 65_530
RUN_TICKS, ALARM_TICKS, CYCLE_TICKS = 50, 5, 60
SAME_READ_MS = 20  # points of one read are published within this time of each other


def is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def close(value: Any, expected: float) -> bool:
    return isinstance(value, float) and math.isclose(value, expected, abs_tol=1e-9)


def one_of(value: Any, candidates: Iterable[float]) -> bool:
    return any(close(value, candidate) for candidate in candidates)


PRESSURES = [150 + 0.5 * i for i in range(10)]
RAM_POSITIONS = [-120_000 + 2_500 * i for i in range(8)]
CYCLE_TIMES = (2.5, 2.75, 3.0, 3.25)

# tag -> (unit, value check, rule)
POINTS: dict[str, tuple[str, Callable[[Any], bool], str]] = {
    "state": ("", lambda v: is_int(v) and v in (0, 1, 2), "integer 0, 1 or 2 (uint16)"),
    "pressure": ("bar", lambda v: one_of(v, [*PRESSURES, -0.8]),
                 "float 150.0..154.5 step 0.5 or -0.8 (int16 x0.1)"),
    "production_count": ("units", lambda v: is_int(v) and PRODUCTION_COUNT_START <= v < 10**8,
                         "integer >= 65530 (uint32, low word first)"),
    "cycle_time": ("s", lambda v: one_of(v, (*CYCLE_TIMES, 0.0)),
                   "float 2.5/2.75/3.0/3.25 or 0.0 (float32, low word first)"),
    "ram_position": ("um", lambda v: is_int(v) and v in RAM_POSITIONS,
                     "integer -120000..-102500 step 2500 (int32, high word first)"),
    "running": ("", lambda v: isinstance(v, bool), "bool (D29010 bit 0)"),
    "door_closed": ("", lambda v: v is True, "true (D29010 bit 1)"),
    "alarm": ("", lambda v: isinstance(v, bool), "bool (D29010 bit 15)"),
    "heartbeat": ("", lambda v: is_int(v) and 0 <= v <= 65535, "integer 0..65535 (uint16)"),
    "motor_power": ("kW", lambda v: one_of(v, (7.75, 0.0)),
                    "float 7.75 or 0.0 (float32, high word first)"),
}
REQUIRED = ("asset", "tag", "value", "unit", "quality", "source_timestamp", "edge_timestamp",
            "protocol")


class InputError(Exception):
    pass


def timestamp(text: str) -> datetime:
    return datetime.strptime(text, "%Y-%m-%dT%H:%M:%S.%fZ")


def read_messages(
    lines: Iterable[str], after_line: int = 0, since: str | None = None
) -> list[Message]:
    """(line number, topic, payload dict or raw text) for industrial/ lines in the window."""
    messages: list[Message] = []
    for number, line in enumerate(lines, start=1):
        if number <= after_line:
            continue
        line = line.rstrip("\n")
        if not line.startswith("industrial/"):
            continue
        topic, _, text = line.partition(" ")
        payload: Any
        try:
            payload = json.loads(text)
        except json.JSONDecodeError:
            payload = text
        if since is not None:
            if not isinstance(payload, dict) or not isinstance(payload.get("edge_timestamp"), str):
                raise InputError(f"line {number}: no edge_timestamp in {text!r}")
            if payload["edge_timestamp"] <= since:
                continue
        messages.append((number, topic, payload))
    return messages


def validate(messages: Sequence[Message], exact: bool) -> list[str]:
    errors: list[str] = []
    seen = set()
    expected = {PREFIX + tag for tag in POINTS}
    for number, topic, data in messages:
        seen.add(topic)
        where = f"line {number} {topic}"
        if topic not in expected:
            errors.append(f"{where}: unexpected topic")
            continue
        if not isinstance(data, dict):
            errors.append(f"{where}: invalid JSON {data!r}")
            continue
        missing = [key for key in REQUIRED if key not in data]
        if missing:
            errors.append(f"{where}: missing fields {missing}")
            continue
        tag = topic[len(PREFIX):]
        unit, check, rule = POINTS[tag]
        if (data["asset"], data["tag"], data["unit"]) != (ASSET, tag, unit):
            errors.append(f"{where}: asset/tag/unit {data['asset']}/{data['tag']}/{data['unit']}")
        if data["protocol"] != "fins_udp":
            errors.append(f"{where}: protocol {data['protocol']!r}, expected fins_udp")
        if data["quality"] != "GOOD":
            errors.append(f"{where}: quality {data['quality']!r}")
        if data["source_timestamp"] is not None:
            errors.append(f"{where}: source_timestamp {data['source_timestamp']!r}, expected null")
        try:
            timestamp(data["edge_timestamp"])
        except (TypeError, ValueError):
            errors.append(f"{where}: edge_timestamp {data['edge_timestamp']!r}")
        if not check(data["value"]):
            errors.append(f"{where}: value {data['value']!r} violates: {rule}")
    if exact and seen != expected:
        errors.append(f"topic set mismatch: unexpected {sorted(seen - expected)}, "
                      f"missing {sorted(expected - seen)}")
    return errors


def reads(messages: Sequence[Message], tags: Sequence[str]) -> list[Read]:
    """Groups the messages of `tags` into reads: same-time messages, each tag at most once."""
    groups: list[Read] = []
    last_time: datetime | None = None
    for number, topic, data in messages:
        tag = topic[len(PREFIX):]
        if tag not in tags or not isinstance(data, dict):
            continue
        moment = timestamp(data["edge_timestamp"])
        gap_ms = None if last_time is None else (moment - last_time).total_seconds() * 1000
        if not groups or gap_ms is None or abs(gap_ms) > SAME_READ_MS or tag in groups[-1]:
            groups.append({})
        groups[-1][tag] = (number, data["value"])
        last_time = moment
    return groups


def check_block1(read: Read) -> str | None:
    """Points of D29001..D29008 of one read must come from one simulator tick n."""
    values = {tag: value for tag, (_, value) in read.items()}
    state = values.get("state")
    if state is None:
        return None
    pressure = values.get("pressure")
    cycle, ram = values.get("cycle_time"), values.get("ram_position")
    if state != 1:  # alarm or idle: the press is stopped
        if (pressure is not None and not close(pressure, -0.8)) or \
           (cycle is not None and not close(cycle, 0.0)) or \
           (ram is not None and ram != -120_000):
            return f"stopped (state {state}) but pressure {pressure}, cycle_time {cycle}, ram {ram}"
        return None
    # Running: pressure gives n mod 10, cycle_time n mod 4, ram_position n mod 8.
    candidates = set(range(40))  # n mod 40 determines all three
    if pressure is not None:
        if not one_of(pressure, PRESSURES):
            return f"running but pressure {pressure}"
        k = round((pressure - 150) / 0.5)
        candidates &= {n for n in range(40) if n % 10 == k}
    if cycle is not None:
        if not one_of(cycle, CYCLE_TIMES):
            return f"running but cycle_time {cycle}"
        k = round((cycle - 2.5) / 0.25)
        candidates &= {n for n in range(40) if n % 4 == k}
    if ram is not None:
        if ram not in RAM_POSITIONS:
            return f"running but ram_position {ram}"
        k = (ram + 120_000) // 2_500
        candidates &= {n for n in range(40) if n % 8 == k}
    if not candidates:
        return f"pressure {pressure}, cycle_time {cycle}, ram_position {ram} are no single tick"
    return None


def check_block2(read: Read) -> str | None:
    """D29010..D29013 of one read: heartbeat n determines running, alarm and motor power."""
    values = {tag: value for tag, (_, value) in read.items()}
    if "heartbeat" not in values:
        return None
    phase = values["heartbeat"] % CYCLE_TICKS  # valid for < 65536 ticks since simulator start
    running = phase < RUN_TICKS
    expected = {"running": running, "alarm": RUN_TICKS <= phase < RUN_TICKS + ALARM_TICKS,
                "door_closed": True}
    for tag, value in expected.items():
        if tag in values and values[tag] is not value:
            return f"heartbeat {values['heartbeat']} (phase {phase}) but {tag} {values[tag]}"
    if "motor_power" in values and not close(values["motor_power"], 7.75 if running else 0.0):
        return (f"heartbeat {values['heartbeat']} (phase {phase}) "
                f"but motor_power {values['motor_power']}")
    return None


def consistency(messages: Sequence[Message], require_crossing: bool) -> tuple[list[str], str]:
    errors: list[str] = []
    block1, block2 = reads(messages, BLOCK1), reads(messages, BLOCK2)
    for read, check in [(r, check_block1) for r in block1] + [(r, check_block2) for r in block2]:
        problem = check(read)
        if problem:
            errors.append(f"line {min(n for n, _ in read.values())}: {problem}")
    # Across reads: no step backwards, except after a simulator restart. A restart resets the
    # heartbeat and the production count; the first block of a poll (with the count) is
    # published before the second (with the heartbeat), so a lower count is accepted only if
    # the next heartbeat confirms the restart.
    last_heartbeat: int | None = None
    last_count: int | None = None
    pending: str | None = None  # (line, message) of a count decrease awaiting confirmation
    restarts = 0
    series = sorted(
        [(n, "heartbeat", v) for r in block2 for t, (n, v) in r.items() if t == "heartbeat"]
        + [(n, "production_count", v) for r in block1 for t, (n, v) in r.items()
           if t == "production_count"])
    for number, tag, value in series:
        if tag == "heartbeat":
            restarted = last_heartbeat is not None and value < last_heartbeat
            if pending is not None and not restarted:
                errors.append(pending)
            restarts += restarted
            pending = None
            last_heartbeat = value
        else:
            if last_count is not None and value < last_count:
                pending = f"line {number}: production_count {value} after {last_count}"
            last_count = value
    if pending is not None:
        errors.append(pending)
    counts = [v for r in block1 for t, (_, v) in r.items() if t == "production_count"]
    crossed = any(c <= 0xFFFF for c in counts) and any(c > 0xFFFF for c in counts)
    if require_crossing and not crossed:
        errors.append("production_count was not seen on both sides of 65535/65536 "
                      f"(min {min(counts, default=None)}, max {max(counts, default=None)})")
    summary = (f"{len(block1)} reads of D29001..D29008, {len(block2)} reads of D29010..D29013, "
               f"{restarts} simulator restart(s)")
    return errors, summary


def topics(names: Iterable[str]) -> list[str]:
    return [name if name.startswith("industrial/") else PREFIX + name for name in names]


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="telemetry_check.py", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("validate", "consistency", "fresh", "silent"))
    parser.add_argument("topics", nargs="*")
    parser.add_argument("--after-line", type=int, default=0)
    parser.add_argument("--since")
    parser.add_argument("--exact", action="store_true")
    parser.add_argument("--require-crossing", action="store_true")
    args = parser.parse_intermixed_args(argv)
    try:
        messages = read_messages(sys.stdin, args.after_line, args.since)
    except InputError as error:
        print(f"  {error}")
        return 2
    if args.command == "validate":
        errors = validate(messages, args.exact)
        summary = f"validated {len(messages)} messages on {len({t for _, t, _ in messages})} topics"
    elif args.command == "consistency":
        errors, summary = consistency(messages, args.require_crossing)
    else:
        wanted = topics(args.topics)
        counts = {topic: 0 for topic in wanted}
        for _, topic, _ in messages:
            if topic in counts:
                counts[topic] += 1
        if args.command == "fresh":
            errors = [f"{topic}: no message" for topic, count in counts.items() if count == 0]
        else:
            errors = [f"{topic}: {count} message(s)" for topic, count in counts.items() if count]
        summary = ", ".join(f"{topic[len(PREFIX):]}={count}" for topic, count in counts.items())
    for problem in errors[:40]:
        print(f"  {problem}")
    if len(errors) > 40:
        print(f"  ... and {len(errors) - 40} more")
    print(f"  {args.command}: {summary}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
