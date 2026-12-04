"""asyncio FINS/UDP server around the deterministic press model and the fault injector."""

from __future__ import annotations

import asyncio
import contextlib
import logging
import socket
import time
from collections import Counter
from collections.abc import Callable

from fins_simulator.model import PressModel
from fins_simulator.protocol import (
    END_NORMAL,
    MEMORY_AREA_READ,
    FinsAddress,
    Limits,
    handle_datagram,
)
from fins_simulator.scenario import FaultInjector, Scenario, Transmission
from fins_simulator.settings import Settings

log = logging.getLogger("fins_simulator")

# Counters reported by the "counters" and "stopped" log events, in this order.
STAT_KEYS = (
    "received",  # datagrams received on the FINS port
    "ignored",  # datagrams not answered (not for this PLC, malformed, no response requested)
    "health",  # requests of the health check node: answered, never faulted, not counted below
    "answered",  # commands a response was built for (before fault injection)
    "normal",  # ... of which with end code 0x0000
    "end_code",  # ... of which with a nonzero end code (invalid or unsupported requests)
    "faulted",  # responses changed, delayed or suppressed by a fault rule
    "sent",  # datagrams sent (duplicates included, suppressed responses excluded)
)


class _Endpoint(asyncio.DatagramProtocol):
    def __init__(self, on_datagram: Callable[[bytes, tuple[str, int]], None]) -> None:
        self._on_datagram = on_datagram

    def datagram_received(self, data: bytes, addr: tuple[str, int]) -> None:
        self._on_datagram(data, addr)

    def error_received(self, exc: Exception) -> None:
        # E.g. ICMP port unreachable after a response to a client that has gone away.
        log.debug("socket error", extra={"event": "socket_error", "error": str(exc)})


class FinsServer:
    """Answers FINS commands; the model advances one tick per tick period."""

    def __init__(
        self,
        settings: Settings,
        scenario: Scenario | None = None,
        scenario_source: str = "",
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self._settings = settings
        self._plc = FinsAddress(settings.network, settings.node, settings.unit)
        self._healthcheck_node = settings.effective_healthcheck_node
        self._limits = Limits(settings.dm_area_words, settings.max_words_per_read)
        self._model = PressModel()
        self._clock = clock
        self._scenario = scenario if scenario is not None else Scenario()
        self._scenario_source = scenario_source
        self._injector = FaultInjector(self._scenario.faults, clock)
        self._transport: asyncio.DatagramTransport | None = None
        self._alternate: asyncio.DatagramTransport | None = None
        self._pending: set[asyncio.Task[None]] = set()
        self._stats: Counter[str] = Counter({key: 0 for key in STAT_KEYS})
        self._reported: set[tuple[object, ...]] = set()

    # ---- Introspection (tests, logs) -----------------------------------------------------------

    @property
    def port(self) -> int:
        """The bound FINS port (useful with port 0)."""
        return self._bound_port(self._transport)

    @property
    def alternate_port(self) -> int:
        """The port `wrong_sender` faults answer from."""
        return self._bound_port(self._alternate)

    @property
    def model(self) -> PressModel:
        return self._model

    @property
    def scenario(self) -> Scenario:
        return self._scenario

    @property
    def injector(self) -> FaultInjector:
        return self._injector

    def stats(self) -> dict[str, int]:
        return {key: self._stats[key] for key in STAT_KEYS}

    @staticmethod
    def _bound_port(transport: asyncio.DatagramTransport | None) -> int:
        if transport is None:
            raise RuntimeError("server is not started")
        return int(transport.get_extra_info("sockname")[1])

    # ---- Lifecycle -----------------------------------------------------------------------------

    async def start(self) -> None:
        loop = asyncio.get_running_loop()
        host = self._settings.host
        self._transport, _ = await loop.create_datagram_endpoint(
            lambda: _Endpoint(self._on_datagram),
            local_addr=(host, self._settings.port),
            family=socket.AF_INET,
        )
        # Second socket for `wrong_sender` faults; anything it receives is dropped.
        self._alternate, _ = await loop.create_datagram_endpoint(
            lambda: _Endpoint(lambda data, addr: None),
            local_addr=(host, 0),
            family=socket.AF_INET,
        )
        log.info(
            "listening",
            extra={
                "event": "started",
                "endpoint": f"{host}:{self.port}",
                "plc": f"{self._plc.network}.{self._plc.node}.{self._plc.unit}",
                "dm_area_words": self._limits.dm_area_words,
                "max_words_per_read": self._limits.max_words_per_read,
                "response_port": self._settings.response_port or "request",
                "tick_ms": self._settings.tick_ms,
                "healthcheck_node": self._healthcheck_node,
            },
        )
        self._log_scenario()

    async def run(self, stop: asyncio.Event) -> None:
        """Advances the model on a fixed tick grid and logs summaries until `stop` is set."""
        loop = asyncio.get_running_loop()
        period = self._settings.tick_ms / 1000.0
        next_tick = loop.time() + period
        summary_period = float(self._settings.summary_s)
        next_summary = loop.time() + summary_period if summary_period else float("inf")
        while not stop.is_set():
            wake = min(next_tick, next_summary)
            with contextlib.suppress(TimeoutError):
                await asyncio.wait_for(stop.wait(), timeout=max(0.0, wake - loop.time()))
            if stop.is_set():
                break
            now = loop.time()
            if now >= next_tick:
                if not self._scenario.freeze:
                    self._model.advance()
                next_tick += period
            if now >= next_summary:
                log.info("counters", extra={"event": "counters", **self._report()})
                next_summary += summary_period

    async def stop(self) -> None:
        """Cancels delayed responses and closes both sockets."""
        if self._transport is None:
            return
        pending = list(self._pending)
        for task in pending:
            task.cancel()
        await asyncio.gather(*pending, return_exceptions=True)
        for transport in (self._transport, self._alternate):
            if transport is not None:
                transport.close()
        self._transport = self._alternate = None
        log.info("stopped", extra={"event": "stopped", **self._report()})

    def set_scenario(self, scenario: Scenario, source: str = "") -> None:
        """Replaces the active scenario; its rule counters and time windows start now."""
        self._scenario = scenario
        self._scenario_source = source
        self._injector = FaultInjector(scenario.faults, self._clock)
        self._reported = {key for key in self._reported if key[0] != "fault"}
        self._log_scenario()

    # ---- Request handling ----------------------------------------------------------------------

    def _read_words(self, start: int, count: int) -> list[int]:
        words = self._model.words()
        overrides = self._scenario.memory
        return [
            overrides.get(address, words.get(address, 0)) for address in range(start, start + count)
        ]

    def _on_datagram(self, data: bytes, addr: tuple[str, int]) -> None:
        self._stats["received"] += 1
        outcome = handle_datagram(data, self._plc, self._limits, self._read_words)
        peer = f"{addr[0]}:{addr[1]}"
        if outcome.response is None or outcome.header is None:
            self._stats["ignored"] += 1
            self._report_once(
                ("ignored", peer, outcome.ignored),
                logging.DEBUG if outcome.ignored == "no_response_requested" else logging.WARNING,
                "datagram not answered",
                {
                    "event": "request_ignored",
                    "peer": peer,
                    "reason": outcome.ignored,
                    "destination": _address(outcome.header.destination) if outcome.header else None,
                },
            )
            return
        destination = (addr[0], self._settings.response_port or addr[1])
        if outcome.header.source.node == self._healthcheck_node:
            # The health check measures the simulator, not the scenario: never faulted, and not
            # seen by the fault rules, whose counters stay those of the other clients.
            self._stats["health"] += 1
            self._send(Transmission(outcome.response), destination)
            return
        self._stats["answered"] += 1
        self._stats["normal" if outcome.end_code == END_NORMAL else "end_code"] += 1
        if outcome.command != MEMORY_AREA_READ:
            self._report_once(
                ("command", peer, outcome.command),
                logging.WARNING,
                "command not supported by this read-only simulator",
                {
                    "event": "command_rejected",
                    "peer": peer,
                    "command": f"0x{outcome.command:04X}",
                    "end_code": f"0x{outcome.end_code:04X}",
                },
            )
        rule, transmissions = self._injector.apply(
            outcome.header.source.node, outcome.read, outcome.response
        )
        read = outcome.read
        log.debug(
            "request",
            extra={
                "event": "request",
                "peer": peer,
                "source": _address(outcome.header.source),
                "sid": outcome.header.sid,
                "command": f"0x{outcome.command:04X}",
                "start": read.start if read else None,
                "count": read.count if read else None,
                "end_code": f"0x{outcome.end_code:04X}",
                "fault": rule.name if rule else None,
            },
        )
        if rule is not None:
            self._stats["faulted"] += 1
            self._report_once(
                ("fault", rule.name),
                logging.INFO,
                "fault injected (later injections of this rule are logged at DEBUG)",
                {
                    "event": "fault_injected",
                    "rule": rule.name,
                    "type": rule.type,
                    "peer": peer,
                    "sid": outcome.header.sid,
                },
            )
        for transmission in transmissions:
            self._send(transmission, destination)

    def _send(self, transmission: Transmission, destination: tuple[str, int]) -> None:
        if transmission.delay_s <= 0:
            self._send_now(transmission, destination)
            return
        task = asyncio.get_running_loop().create_task(self._send_later(transmission, destination))
        self._pending.add(task)
        task.add_done_callback(self._pending.discard)

    async def _send_later(self, transmission: Transmission, destination: tuple[str, int]) -> None:
        await asyncio.sleep(transmission.delay_s)
        self._send_now(transmission, destination)

    def _send_now(self, transmission: Transmission, destination: tuple[str, int]) -> None:
        transport = self._alternate if transmission.alternate_sender else self._transport
        if transport is None or transport.is_closing():
            return
        transport.sendto(transmission.data, destination)
        self._stats["sent"] += 1

    # ---- Logging -------------------------------------------------------------------------------

    def _report_once(
        self, key: tuple[object, ...], level: int, message: str, extra: dict[str, object]
    ) -> None:
        """Logs the first occurrence of `key` at `level` and repeats at DEBUG."""
        first = key not in self._reported
        self._reported.add(key)
        log.log(level if first else logging.DEBUG, message, extra=extra)

    def _report(self) -> dict[str, object]:
        report: dict[str, object] = dict(self.stats())
        report["tick"] = self._model.tick
        if self._injector.rules:
            report["faults_applied"] = self._injector.applied()
        return report

    def _log_scenario(self) -> None:
        scenario = self._scenario
        if not (scenario.faults or scenario.memory or scenario.freeze or self._scenario_source):
            return
        log.info(
            "fault scenario active",
            extra={
                "event": "scenario_loaded",
                "source": self._scenario_source or None,
                "description": scenario.description,
                "faults": [f"{rule.name}={rule.type}" for rule in scenario.faults],
                "memory_overrides": len(scenario.memory),
                "freeze": scenario.freeze,
            },
        )


def _address(address: FinsAddress) -> str:
    return f"{address.network}.{address.node}.{address.unit}"
