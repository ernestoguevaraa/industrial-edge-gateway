"""Checks the MQTT telemetry of the SLMP demo against the simulator's documented register map.

Standard library only (runs on the host or inside the slmp-simulator container). Input on stdin:
`mosquitto_sub -v` lines, "<topic> <payload>". Lines outside industrial/ are ignored.

    python telemetry_validator.py validate          # every topic present, every payload valid
    python telemetry_validator.py fresh SINCE TAG.. # each TAG has a message with edge_timestamp
                                                    # later than SINCE (UTC, ...T..:..:..sssZ)

Exit code 0 on success, 1 on a failed check (reasons on stdout), 2 for invalid usage.
The expected values come from slmp-simulator/README.md and configs/gateway.slmp.example.yaml.
"""

from __future__ import annotations

import json
import math
import re
import sys
from collections.abc import Callable, Iterable

PREFIX = "industrial/site01/line02/filler01/"
ASSET = "site01.line02.filler01"
TIMESTAMP = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$")
REQUIRED = ("asset", "tag", "value", "unit", "quality", "source_timestamp", "edge_timestamp",
            "protocol")


def is_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def is_float(value: object) -> bool:
    return isinstance(value, float)


def close(value: object, expected: float) -> bool:
    return is_float(value) and math.isclose(value, expected, abs_tol=1e-9)


# tag -> (unit, check, rule shown on failure)
POINTS: dict[str, tuple[str, Callable[[object], bool], str]] = {
    "state": ("", lambda v: is_int(v) and v in (1, 2), "integer 1 (stopped) or 2 (running)"),
    "temperature": ("degC", lambda v: close(v, -12.5), "float -12.5 (int16 -125 x0.1)"),
    "bottle_count": ("units", lambda v: is_int(v) and v >= 100_000,
                     "integer >= 100000 (uint32 low word first)"),
    "fill_volume": ("ml", lambda v: close(v, 500.25) or close(v, 0.0),
                    "float 500.25 or 0.0 (float32 low word first)"),
    "running": ("", lambda v: isinstance(v, bool), "bool (D200 bit 0)"),
    "alarm": ("", lambda v: isinstance(v, bool), "bool (D200 bit 15)"),
    "line_speed_delta": ("1/min", lambda v: is_int(v) and v == -3500,
                         "integer -3500 (int32 high word first)"),
    "nozzle_pressure": ("bar", lambda v: close(v, 2.5), "float 2.5 (float32 high word first)"),
    "heartbeat": ("", lambda v: is_int(v) and 0 <= v <= 65535, "integer 0..65535 (uint16)"),
}


def messages(lines: Iterable[str]) -> Iterable[tuple[str, str]]:
    for line in lines:
        topic, _, payload = line.rstrip("\n").partition(" ")
        if topic.startswith("industrial/"):
            yield topic, payload


def check_payload(topic: str, payload: str) -> list[str]:
    tag = topic[len(PREFIX):]
    try:
        data = json.loads(payload)
    except json.JSONDecodeError as error:
        return [f"{topic}: invalid JSON ({error})"]
    missing = [key for key in REQUIRED if key not in data]
    if missing:
        return [f"{topic}: missing fields {missing}"]
    unit, check, rule = POINTS[tag]
    errors = []
    expected = {"asset": ASSET, "tag": tag, "unit": unit, "quality": "GOOD",
                "protocol": "slmp_tcp", "source_timestamp": None}
    for key, value in expected.items():
        if data[key] != value:
            errors.append(f"{topic}: {key} is {data[key]!r}, expected {value!r}")
    if not isinstance(data["edge_timestamp"], str) or not TIMESTAMP.match(data["edge_timestamp"]):
        errors.append(f"{topic}: edge_timestamp {data['edge_timestamp']!r} is not UTC ms")
    if not check(data["value"]):
        errors.append(f"{topic}: value {data['value']!r}, expected {rule}")
    return errors


def validate(lines: Iterable[str]) -> int:
    expected = {PREFIX + tag for tag in POINTS}
    seen: dict[str, int] = {}
    errors: list[str] = []
    for topic, payload in messages(lines):
        if topic not in expected:
            errors.append(f"unexpected topic {topic}")
            continue
        seen[topic] = seen.get(topic, 0) + 1
        errors.extend(check_payload(topic, payload))
    errors.extend(f"no message on {topic}" for topic in sorted(expected - set(seen)))
    for error in errors[:20]:
        print(f"  {error}")
    if len(errors) > 20:
        print(f"  ... {len(errors) - 20} more")
    print(f"  {sum(seen.values())} messages on {len(seen)}/{len(expected)} topics, "
          f"{len(errors)} problem(s)")
    return 1 if errors else 0


def fresh(lines: Iterable[str], since: str, tags: list[str]) -> int:
    topics = {PREFIX + tag for tag in tags}
    first: dict[str, str] = {}
    for topic, payload in messages(lines):
        if topic not in topics or topic in first:
            continue
        try:
            stamp = json.loads(payload)["edge_timestamp"]
        except (json.JSONDecodeError, KeyError, TypeError):
            print(f"  invalid payload on {topic}: {payload}")
            return 1
        if stamp > since:
            first[topic] = stamp
    missing = sorted(topics - set(first))
    if missing:
        print(f"  no message after {since} on: {', '.join(missing)}")
        return 1
    print(f"  fresh telemetry after {since} on {', '.join(sorted(tags))}")
    return 0


def main(argv: list[str]) -> int:
    if argv[1:2] == ["validate"] and len(argv) == 2:
        return validate(sys.stdin)
    if argv[1:2] == ["fresh"] and len(argv) >= 4 and all(tag in POINTS for tag in argv[3:]):
        return fresh(sys.stdin, argv[2], argv[3:])
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
