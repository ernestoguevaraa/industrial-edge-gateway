"""Fault scenarios: deterministic misbehaviour injected into the simulator's responses.

A scenario is a JSON file (format in README.md, examples in scenarios/):

    {
      "description": "PLC answers every third read late",
      "freeze": false,
      "memory": {"29005": [0, "0x7FC0"]},
      "faults": [{"type": "delay", "delay_ms": 800, "every": 3}]
    }

- `faults` is an ordered list of rules. For every request the simulator would answer, the first
  rule that applies transforms the response; later rules are not consulted. Without an applying
  rule the normal response is sent.
- A rule's selector decides whether it applies. Filters (`dm_start`/`dm_end`, `source_node`,
  `after_s`/`until_s`) choose the requests the rule *sees*; among those, it applies to every
  `every`-th one after the first `skip`, at most `count` times. A seen request the rule does not
  apply to falls through to the next rule. Everything is counted per rule, so the same request
  sequence always produces the same faults.
- `memory` overrides DM words (e.g. a NaN float32); `freeze` stops the process model, so the
  PLC keeps answering with unchanging values.

Loading is strict: unknown keys, wrong types and out-of-range values are errors, so a typo never
silently disables a fault.
"""

from __future__ import annotations

import json
import math
import time
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from fins_simulator.protocol import MEMORY_AREA_READ, DmRead

MAX_DELAY_MS = 60_000

FAULT_TYPES = (
    "drop",  # no response at all (a lost datagram or a silent PLC)
    "delay",  # the response is sent delay_ms late
    "duplicate",  # the response is sent `copies` times, interval_ms apart
    "end_code",  # the response carries `end_code` and no data
    "wrong_sid",  # the response's SID is the request's SID + 1
    "wrong_route",  # the response's destination node is not the requester's node
    "wrong_command",  # the response's command echo is `command`
    "not_response",  # the response's ICF lacks the response bit (0x40)
    "truncate",  # only the first `length` bytes are sent (default: all but the last two)
    "trailing",  # `extra_bytes` zero bytes are appended
    "wrong_sender",  # the response comes from another UDP port of the simulator
)

_SELECTOR_KEYS = (
    "dm_start",
    "dm_end",
    "source_node",
    "skip",
    "every",
    "count",
    "after_s",
    "until_s",
)
# The parameters each type accepts; "delay_ms" is common to all but "drop".
_PARAMETER_KEYS = {
    "drop": (),
    "delay": ("delay_ms",),
    "duplicate": ("delay_ms", "copies", "interval_ms"),
    "end_code": ("delay_ms", "end_code"),
    "wrong_sid": ("delay_ms",),
    "wrong_route": ("delay_ms",),
    "wrong_command": ("delay_ms", "command"),
    "not_response": ("delay_ms",),
    "truncate": ("delay_ms", "length"),
    "trailing": ("delay_ms", "extra_bytes"),
    "wrong_sender": ("delay_ms",),
}
_SCENARIO_KEYS = ("description", "freeze", "memory", "faults")
DEFAULT_WRONG_COMMAND = 0x0501  # Controller Data Read: any echo other than 01 01 will do


class ScenarioError(ValueError):
    pass


@dataclass(frozen=True)
class Selector:
    dm_start: int | None = None
    dm_end: int | None = None
    source_node: int | None = None
    skip: int = 0
    every: int = 1
    count: int | None = None
    after_s: float | None = None
    until_s: float | None = None

    def sees(self, source_node: int, read: DmRead | None, elapsed_s: float) -> bool:
        if self.dm_start is not None:
            dm_end = self.dm_start if self.dm_end is None else self.dm_end
            if read is None or not read.overlaps(self.dm_start, dm_end):
                return False
        if self.source_node is not None and source_node != self.source_node:
            return False
        if self.after_s is not None and elapsed_s < self.after_s:
            return False
        return self.until_s is None or elapsed_s < self.until_s


@dataclass(frozen=True)
class FaultRule:
    name: str
    type: str
    selector: Selector = Selector()
    delay_ms: int = 0
    copies: int = 2
    interval_ms: int = 0
    end_code: int = 0
    command: int = DEFAULT_WRONG_COMMAND
    length: int | None = None
    extra_bytes: int = 2


@dataclass(frozen=True)
class Scenario:
    description: str = ""
    freeze: bool = False
    memory: Mapping[int, int] = field(default_factory=dict)
    faults: tuple[FaultRule, ...] = ()


@dataclass(frozen=True)
class Transmission:
    """One datagram to send: `delay_s` after the request, optionally from the other socket."""

    data: bytes
    delay_s: float = 0.0
    alternate_sender: bool = False


# ---- Parsing ------------------------------------------------------------------------------------


def _integer(value: Any, where: str, low: int, high: int, allow_hex: bool = False) -> int:
    if allow_hex and isinstance(value, str):
        text = value.strip().lower()
        if not text.startswith("0x"):
            raise ScenarioError(f"{where}: expected an integer or a '0x...' string, got {value!r}")
        try:
            value = int(text, 16)
        except ValueError:
            raise ScenarioError(f"{where}: invalid hexadecimal number {value!r}") from None
    if isinstance(value, bool) or not isinstance(value, int):
        raise ScenarioError(f"{where}: expected an integer, got {value!r}")
    if not low <= value <= high:
        raise ScenarioError(f"{where}: must be in {low}..{high}, got {value}")
    return value


def _seconds(value: Any, where: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise ScenarioError(f"{where}: expected a number of seconds, got {value!r}")
    if value < 0:
        raise ScenarioError(f"{where}: must not be negative, got {value}")
    return float(value)


def _object(value: Any, where: str, allowed: Sequence[str]) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ScenarioError(f"{where}: expected an object, got {type(value).__name__}")
    unknown = sorted(set(value) - set(allowed))
    if unknown:
        raise ScenarioError(f"{where}: unknown key(s) {', '.join(unknown)}")
    return value


def _selector(rule: dict[str, Any], where: str) -> Selector:
    def optional_int(key: str, low: int, high: int) -> int | None:
        return None if key not in rule else _integer(rule[key], f"{where}.{key}", low, high)

    dm_start = optional_int("dm_start", 0, 0xFFFF)
    dm_end = optional_int("dm_end", 0, 0xFFFF)
    if dm_end is not None and dm_start is None:
        raise ScenarioError(f"{where}.dm_end: requires dm_start")
    if dm_start is not None and dm_end is not None and dm_end < dm_start:
        raise ScenarioError(f"{where}.dm_end: must not be below dm_start")
    after_s = None if "after_s" not in rule else _seconds(rule["after_s"], f"{where}.after_s")
    until_s = None if "until_s" not in rule else _seconds(rule["until_s"], f"{where}.until_s")
    if after_s is not None and until_s is not None and until_s <= after_s:
        raise ScenarioError(f"{where}.until_s: must be greater than after_s")
    return Selector(
        dm_start=dm_start,
        dm_end=dm_end,
        source_node=optional_int("source_node", 0, 255),
        skip=_integer(rule.get("skip", 0), f"{where}.skip", 0, 1_000_000_000),
        every=_integer(rule.get("every", 1), f"{where}.every", 1, 1_000_000_000),
        count=optional_int("count", 1, 1_000_000_000),
        after_s=after_s,
        until_s=until_s,
    )


def _rule(value: Any, index: int) -> FaultRule:
    where = f"faults[{index}]"
    if not isinstance(value, dict):
        raise ScenarioError(f"{where}: expected an object, got {type(value).__name__}")
    kind = value.get("type")
    if kind not in FAULT_TYPES:
        raise ScenarioError(f"{where}.type: must be one of {', '.join(FAULT_TYPES)}, got {kind!r}")
    rule = _object(value, where, ("type", "name", *_SELECTOR_KEYS, *_PARAMETER_KEYS[kind]))
    name = rule.get("name", f"rule{index}")
    if not isinstance(name, str) or not name:
        raise ScenarioError(f"{where}.name: expected a non-empty string")
    parameters: dict[str, Any] = {}
    if "delay_ms" in rule or kind == "delay":
        if "delay_ms" not in rule:
            raise ScenarioError(f"{where}.delay_ms: required for type delay")
        low = 1 if kind == "delay" else 0
        parameters["delay_ms"] = _integer(rule["delay_ms"], f"{where}.delay_ms", low, MAX_DELAY_MS)
    if kind == "duplicate":
        parameters["copies"] = _integer(rule.get("copies", 2), f"{where}.copies", 2, 10)
        parameters["interval_ms"] = _integer(
            rule.get("interval_ms", 0), f"{where}.interval_ms", 0, MAX_DELAY_MS
        )
    elif kind == "end_code":
        if "end_code" not in rule:
            raise ScenarioError(f"{where}.end_code: required for type end_code")
        parameters["end_code"] = _integer(
            rule["end_code"], f"{where}.end_code", 0x0001, 0xFFFF, allow_hex=True
        )
    elif kind == "wrong_command":
        command = _integer(
            rule.get("command", DEFAULT_WRONG_COMMAND), f"{where}.command", 0, 0xFFFF, True
        )
        if command == MEMORY_AREA_READ:
            raise ScenarioError(f"{where}.command: must differ from 0x0101")
        parameters["command"] = command
    elif kind == "truncate" and "length" in rule:
        parameters["length"] = _integer(rule["length"], f"{where}.length", 0, 65_535)
    elif kind == "trailing":
        parameters["extra_bytes"] = _integer(
            rule.get("extra_bytes", 2), f"{where}.extra_bytes", 1, 1024
        )
    return FaultRule(name=name, type=kind, selector=_selector(rule, where), **parameters)


def _memory(value: Any) -> dict[int, int]:
    if not isinstance(value, dict):
        raise ScenarioError(f"memory: expected an object, got {type(value).__name__}")
    memory: dict[int, int] = {}
    for key, words in value.items():
        where = f"memory[{key!r}]"
        text = key[1:] if key[:1] in ("D", "d") else key
        if not text.isdigit():
            raise ScenarioError(f"{where}: keys are decimal DM word numbers such as '29005'")
        start = _integer(int(text), where, 0, 0xFFFF)
        sequence = words if isinstance(words, list) else [words]
        if not sequence:
            raise ScenarioError(f"{where}: expected a word or a non-empty list of words")
        if start + len(sequence) > 0x1_0000:
            raise ScenarioError(f"{where}: the words run past D65535")
        for offset, word in enumerate(sequence):
            address = start + offset
            if address in memory:
                raise ScenarioError(f"{where}: D{address} is set more than once")
            memory[address] = _integer(word, f"{where}[{offset}]", 0, 0xFFFF, allow_hex=True)
    return memory


def parse_scenario(document: Any) -> Scenario:
    scenario = _object(document, "scenario", _SCENARIO_KEYS)
    description = scenario.get("description", "")
    if not isinstance(description, str):
        raise ScenarioError("description: expected a string")
    freeze = scenario.get("freeze", False)
    if not isinstance(freeze, bool):
        raise ScenarioError("freeze: expected true or false")
    faults = scenario.get("faults", [])
    if not isinstance(faults, list):
        raise ScenarioError("faults: expected a list")
    rules = tuple(_rule(rule, index) for index, rule in enumerate(faults))
    names = [rule.name for rule in rules]
    duplicates = sorted({name for name in names if names.count(name) > 1})
    if duplicates:
        raise ScenarioError(f"faults: duplicate rule name(s) {', '.join(duplicates)}")
    return Scenario(
        description=description,
        freeze=freeze,
        memory=_memory(scenario.get("memory", {})),
        faults=rules,
    )


def load_scenario(path: str | Path) -> Scenario:
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError as error:
        raise ScenarioError(f"{path}: cannot read: {error.strerror or error}") from None
    try:
        document = json.loads(text)
    except json.JSONDecodeError as error:
        raise ScenarioError(f"{path}: invalid JSON: {error}") from None
    try:
        return parse_scenario(document)
    except ScenarioError as error:
        raise ScenarioError(f"{path}: {error}") from None


# ---- Injection ----------------------------------------------------------------------------------


def _transform(rule: FaultRule, response: bytes) -> list[Transmission]:
    delay_s = rule.delay_ms / 1000.0
    data = bytearray(response)
    match rule.type:
        case "drop":
            return []
        case "duplicate":
            return [
                Transmission(response, (rule.delay_ms + copy * rule.interval_ms) / 1000.0)
                for copy in range(rule.copies)
            ]
        case "wrong_sender":
            return [Transmission(response, delay_s, alternate_sender=True)]
        case "end_code":
            data = data[:12] + rule.end_code.to_bytes(2, "big")
        case "wrong_sid":
            data[9] = (data[9] + 1) & 0xFF
        case "wrong_route":
            data[4] = data[4] % 254 + 1  # another node in 1..254
        case "wrong_command":
            data[10:12] = rule.command.to_bytes(2, "big")
        case "not_response":
            data[0] &= ~0x40 & 0xFF
        case "truncate":
            data = data[: rule.length] if rule.length is not None else data[:-2]
        case "trailing":
            data += bytes(rule.extra_bytes)
        case "delay":
            pass
    return [Transmission(bytes(data), delay_s)]


class FaultInjector:
    """Applies a scenario's rules to responses; counters start when the injector is created."""

    def __init__(
        self, faults: Sequence[FaultRule], clock: Callable[[], float] = time.monotonic
    ) -> None:
        self._rules = tuple(faults)
        self._clock = clock
        self._started = clock()
        self._seen = [0] * len(self._rules)
        self._applied = [0] * len(self._rules)

    @property
    def rules(self) -> tuple[FaultRule, ...]:
        return self._rules

    def applied(self) -> dict[str, int]:
        """Applications per rule name, in rule order."""
        return {rule.name: count for rule, count in zip(self._rules, self._applied, strict=True)}

    def _applies(self, index: int) -> bool:
        selector = self._rules[index].selector
        position = self._seen[index]
        self._seen[index] += 1
        if position < selector.skip:
            return False
        if (position - selector.skip + 1) % selector.every != 0:
            return False
        return selector.count is None or self._applied[index] < selector.count

    def apply(
        self, source_node: int, read: DmRead | None, response: bytes
    ) -> tuple[FaultRule | None, list[Transmission]]:
        """The rule that applied (None: no fault) and the datagrams to send for `response`."""
        elapsed_s = self._clock() - self._started
        for index, rule in enumerate(self._rules):
            if rule.selector.sees(source_node, read, elapsed_s) and self._applies(index):
                self._applied[index] += 1
                return rule, _transform(rule, response)
        return None, [Transmission(response)]
