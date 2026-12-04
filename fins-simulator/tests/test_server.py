"""The asyncio server over real UDP sockets on 127.0.0.1."""

from __future__ import annotations

import asyncio
import logging
import socket
import time

import pytest

from fins_simulator import healthcheck
from fins_simulator.client import read_dm
from fins_simulator.protocol import FinsAddress
from fins_simulator.scenario import parse_scenario
from fins_simulator.server import FinsServer
from fins_simulator.settings import Settings

PLC = FinsAddress(0, 10, 0)
GATEWAY = FinsAddress(0, 20, 0)
QUIET_S = 0.3  # how long "no datagram arrives" is observed


def dm_read(start: int, count: int, sid: int = 1, node: int = 10, source_node: int = 20) -> bytes:
    return bytes(
        [
            0x80,
            0x00,
            0x02,
            0,
            node,
            0,
            0,
            source_node,
            0,
            sid,
            0x01,
            0x01,
            0x82,
            start >> 8,
            start & 0xFF,
            0x00,
            count >> 8,
            count & 0xFF,
        ]
    )


def words_of(response: bytes) -> list[int]:
    data = response[14:]
    return [int.from_bytes(data[i : i + 2], "big") for i in range(0, len(data), 2)]


class UdpClient(asyncio.DatagramProtocol):
    """A UDP socket that queues everything it receives, with the sender."""

    def __init__(self) -> None:
        self.received: asyncio.Queue[tuple[bytes, tuple[str, int]]] = asyncio.Queue()
        self.transport: asyncio.DatagramTransport | None = None

    @classmethod
    async def open(cls, local_port: int = 0) -> UdpClient:
        loop = asyncio.get_running_loop()
        transport, client = await loop.create_datagram_endpoint(
            cls, local_addr=("127.0.0.1", local_port), family=socket.AF_INET
        )
        client.transport = transport
        return client

    def connection_made(self, transport) -> None:
        self.transport = transport

    def datagram_received(self, data: bytes, addr) -> None:
        self.received.put_nowait((data, addr))

    @property
    def port(self) -> int:
        return self.transport.get_extra_info("sockname")[1]

    def send(self, data: bytes, port: int) -> None:
        self.transport.sendto(data, ("127.0.0.1", port))

    async def receive(self, timeout: float = 2.0) -> tuple[bytes, tuple[str, int]]:
        return await asyncio.wait_for(self.received.get(), timeout)

    async def nothing_within(self, seconds: float = QUIET_S) -> bool:
        try:
            await asyncio.wait_for(self.received.get(), seconds)
        except TimeoutError:
            return True
        return False

    async def request(self, server: FinsServer, data: bytes) -> bytes:
        self.send(data, server.port)
        response, sender = await self.receive()
        assert sender == ("127.0.0.1", server.port)
        return response

    def close(self) -> None:
        self.transport.close()


@pytest.fixture
async def start_server():
    servers: list[FinsServer] = []

    async def start(scenario: dict | None = None, **overrides) -> FinsServer:
        options = {"host": "127.0.0.1", "port": 0, "tick_ms": 100, "summary_s": 0} | overrides
        settings = Settings(**options)
        server = FinsServer(settings.validate(), parse_scenario(scenario) if scenario else None)
        await server.start()
        servers.append(server)
        return server

    yield start
    for server in servers:
        await server.stop()


@pytest.fixture
async def client():
    opened: list[UdpClient] = []

    async def open_client(local_port: int = 0) -> UdpClient:
        udp = await UdpClient.open(local_port)
        opened.append(udp)
        return udp

    yield open_client
    for udp in opened:
        udp.close()


async def test_serves_the_documented_map_from_the_fins_port(start_server, client):
    server = await start_server()
    udp = await client()
    first = await udp.request(server, dm_read(29001, 8, sid=7))
    assert first[:14] == bytes.fromhex("C0 00 02 00 14 00 00 0A 00 07 01 01 00 00")
    assert words_of(first) == [1, 1500, 0xFFFA, 0, 0, 0x4020, 0xFFFE, 0x2B40]
    second = await udp.request(server, dm_read(29010, 4, sid=8))
    assert words_of(second) == [0x0003, 0, 0x40F8, 0x0000]
    assert server.stats() == {
        "received": 2,
        "ignored": 0,
        "health": 0,
        "answered": 2,
        "normal": 2,
        "end_code": 0,
        "faulted": 0,
        "sent": 2,
    }


async def test_answers_each_client_with_its_own_route_and_sid(start_server, client):
    server = await start_server()
    first, second = await client(), await client()
    first.send(dm_read(29011, 1, sid=0x11, source_node=20), server.port)
    second.send(dm_read(29011, 1, sid=0x22, source_node=30), server.port)
    (a, _), (b, _) = await first.receive(), await second.receive()
    assert (a[4], a[9], b[4], b[9]) == (20, 0x11, 30, 0x22)
    assert await first.nothing_within() and await second.nothing_within(0.05)


async def test_ignores_requests_for_another_node_and_reports_once(start_server, client, caplog):
    caplog.set_level(logging.DEBUG, logger="fins_simulator")
    server = await start_server()
    udp = await client()
    for sid in (1, 2):
        udp.send(dm_read(29001, 1, sid=sid, node=11), server.port)
    assert await udp.nothing_within()
    assert server.stats()["ignored"] == 2 and server.stats()["sent"] == 0
    ignored = [r for r in caplog.records if getattr(r, "event", "") == "request_ignored"]
    assert [r.levelno for r in ignored] == [logging.WARNING, logging.DEBUG]
    assert ignored[0].reason == "destination_mismatch" and ignored[0].destination == "0.11.0"


async def test_write_commands_are_refused_and_memory_is_unchanged(start_server, client, caplog):
    server = await start_server()
    udp = await client()
    write = bytes.fromhex("80 00 02 00 0A 00 00 14 00 05 01 02 82 71 49 00 00 01 00 00")
    response = await udp.request(server, write)
    assert response == bytes.fromhex("C0 00 02 00 14 00 00 0A 00 05 01 02 04 01")
    assert words_of(await udp.request(server, dm_read(29001, 1))) == [1]
    rejected = [r for r in caplog.records if getattr(r, "event", "") == "command_rejected"]
    assert len(rejected) == 1 and rejected[0].command == "0x0102"
    assert server.stats()["end_code"] == 1


async def test_model_advances_once_per_tick(start_server, client):
    server = await start_server(tick_ms=100)
    stop = asyncio.Event()
    runner = asyncio.create_task(server.run(stop))
    await asyncio.sleep(0.55)
    stop.set()
    await runner
    assert 4 <= server.model.tick <= 6
    udp = await client()
    heartbeat = words_of(await udp.request(server, dm_read(29011, 1)))[0]
    assert heartbeat == server.model.tick


async def test_freeze_keeps_the_values(start_server):
    server = await start_server({"freeze": True}, tick_ms=100)
    stop = asyncio.Event()
    runner = asyncio.create_task(server.run(stop))
    await asyncio.sleep(0.35)
    stop.set()
    await runner
    assert server.model.tick == 0


async def test_memory_overrides_replace_model_and_unmapped_words(start_server, client):
    server = await start_server({"memory": {"29005": [0, "0x7FC0"], "100": 42}})
    udp = await client()
    assert words_of(await udp.request(server, dm_read(29004, 3))) == [0, 0, 0x7FC0]
    assert words_of(await udp.request(server, dm_read(99, 3))) == [0, 42, 0]


async def test_end_code_fault_only_for_the_selected_block(start_server, client):
    server = await start_server(
        {"faults": [{"type": "end_code", "end_code": "0x1103", "dm_start": 29010, "dm_end": 29013}]}
    )
    udp = await client()
    assert (await udp.request(server, dm_read(29001, 8)))[12:14] == b"\x00\x00"
    assert (await udp.request(server, dm_read(29010, 4))) == bytes.fromhex(
        "C0 00 02 00 14 00 00 0A 00 01 01 01 11 03"
    )
    assert server.injector.applied() == {"rule0": 1}
    assert server.stats()["faulted"] == 1


async def test_drop_and_delay(start_server, client):
    server = await start_server(
        {"faults": [{"type": "drop", "count": 1}, {"type": "delay", "delay_ms": 250, "count": 1}]}
    )
    udp = await client()
    udp.send(dm_read(29001, 1, sid=1), server.port)
    assert await udp.nothing_within(0.2)
    sent = time.monotonic()
    udp.send(dm_read(29001, 1, sid=2), server.port)
    response, _ = await udp.receive()
    assert time.monotonic() - sent >= 0.24
    assert response[9] == 2
    assert (await udp.request(server, dm_read(29001, 1, sid=3)))[9] == 3  # rules exhausted
    assert server.stats()["sent"] == 2 and server.stats()["faulted"] == 2


async def test_duplicate_sends_every_copy(start_server, client):
    server = await start_server({"faults": [{"type": "duplicate", "copies": 3, "interval_ms": 20}]})
    udp = await client()
    udp.send(dm_read(29001, 2, sid=9), server.port)
    copies = [await udp.receive() for _ in range(3)]
    assert len({data for data, _ in copies}) == 1
    assert await udp.nothing_within()
    assert server.stats()["sent"] == 3


async def test_wrong_sender_answers_from_the_other_port(start_server, client):
    server = await start_server({"faults": [{"type": "wrong_sender"}]})
    udp = await client()
    udp.send(dm_read(29001, 1), server.port)
    response, sender = await udp.receive()
    assert sender == ("127.0.0.1", server.alternate_port) and sender[1] != server.port
    assert words_of(response) == [1]


async def test_fixed_response_port(start_server, client):
    listener = await client()
    server = await start_server(response_port=listener.port)
    requester = await client()
    requester.send(dm_read(29001, 1, sid=4), server.port)
    response, sender = await listener.receive()
    assert response[9] == 4 and sender == ("127.0.0.1", server.port)
    assert await requester.nothing_within()


async def test_set_scenario_replaces_the_rules_and_restarts_counters(start_server, client):
    server = await start_server({"faults": [{"type": "drop", "every": 2}]})
    udp = await client()
    assert (await udp.request(server, dm_read(29001, 1, sid=1)))[9] == 1
    server.set_scenario(
        parse_scenario({"faults": [{"type": "end_code", "end_code": 7, "count": 1}]})
    )
    assert (await udp.request(server, dm_read(29001, 1, sid=2)))[12:14] == b"\x00\x07"
    assert (await udp.request(server, dm_read(29001, 1, sid=3)))[12:14] == b"\x00\x00"
    assert server.injector.applied() == {"rule0": 1}


async def test_stop_cancels_delayed_responses_and_is_idempotent(start_server, client):
    server = await start_server({"faults": [{"type": "delay", "delay_ms": 300}]})
    udp = await client()
    udp.send(dm_read(29001, 1), server.port)
    await asyncio.sleep(0.05)
    await server.stop()
    await server.stop()
    assert await udp.nothing_within(0.5)
    with pytest.raises(RuntimeError):
        _ = server.port


async def test_counters_are_logged_periodically(start_server, caplog):
    caplog.set_level(logging.INFO, logger="fins_simulator")
    server = await start_server(summary_s=1)
    stop = asyncio.Event()
    runner = asyncio.create_task(server.run(stop))
    await asyncio.sleep(1.2)
    stop.set()
    await runner
    counters = [r for r in caplog.records if getattr(r, "event", "") == "counters"]
    assert len(counters) == 1 and counters[0].received == 0


async def test_client_and_healthcheck(start_server, monkeypatch):
    server = await start_server(
        {
            "faults": [
                {"type": "end_code", "end_code": "0x1234", "dm_start": 500},
                {"type": "truncate", "dm_start": 600},
            ]
        }
    )
    result = await asyncio.to_thread(
        read_dm, "127.0.0.1", server.port, 29001, 2, plc=PLC, gateway=GATEWAY
    )
    assert (result.end_code, result.words) == (0, (1, 1500))
    result = await asyncio.to_thread(
        read_dm, "127.0.0.1", server.port, 500, 1, plc=PLC, gateway=GATEWAY
    )
    assert (result.end_code, result.words) == (0x1234, ())
    with pytest.raises(ValueError):
        await asyncio.to_thread(read_dm, "127.0.0.1", server.port, 600, 1, plc=PLC, gateway=GATEWAY)
    with pytest.raises(TimeoutError):
        await asyncio.to_thread(
            read_dm,
            "127.0.0.1",
            server.port,
            0,
            1,
            plc=FinsAddress(0, 11, 0),
            gateway=GATEWAY,
            timeout_s=0.2,
        )
    assert await asyncio.to_thread(healthcheck.check, "127.0.0.1", server.port, PLC)
    monkeypatch.setenv("FINS_SIM_PORT", str(server.port))
    assert await asyncio.to_thread(healthcheck.main) == 0
    monkeypatch.setenv("FINS_SIM_NODE", "11")  # the simulator does not answer node 11
    assert await asyncio.to_thread(healthcheck.main) == 1  # after its 2 s timeout
    monkeypatch.setenv("FINS_SIM_NODE", "not-a-number")
    assert await asyncio.to_thread(healthcheck.main) == 1


async def test_healthcheck_uses_another_source_node_than_the_plc(start_server):
    server = await start_server({"faults": [{"type": "drop", "source_node": 254}]}, node=254)
    plc = FinsAddress(0, 254, 0)
    assert await asyncio.to_thread(healthcheck.check, "127.0.0.1", server.port, plc, 1.0)


async def test_health_check_requests_are_never_faulted_and_consume_no_rule(start_server, client):
    # A scenario that would drop the next request must still drop the gateway's request after
    # any number of health probes (node 254): the probes bypass the rules and their counters.
    server = await start_server({"faults": [{"name": "once", "type": "drop", "count": 1}]})
    udp = await client()
    for sid in (1, 2, 3):
        response = await udp.request(server, dm_read(0, 1, sid=sid, source_node=254))
        assert response[12:14] == b"\x00\x00" and response[4] == 254
    assert server.injector.applied() == {"once": 0}
    udp.send(dm_read(29001, 1, sid=4, source_node=20), server.port)
    assert await udp.nothing_within()  # the rule was still unused: the gateway's read is dropped
    assert server.injector.applied() == {"once": 1}
    stats = server.stats()
    assert (stats["health"], stats["answered"], stats["faulted"]) == (3, 1, 1)


async def test_configured_health_check_node(start_server, client):
    server = await start_server({"faults": [{"type": "drop"}]}, healthcheck_node=99)
    udp = await client()
    assert (await udp.request(server, dm_read(0, 1, source_node=99)))[12:14] == b"\x00\x00"
    udp.send(dm_read(0, 1, source_node=254), server.port)  # 254 is an ordinary client now
    assert await udp.nothing_within()


async def test_healthcheck_passes_whatever_the_scenario(start_server, monkeypatch):
    server = await start_server({"faults": [{"type": "drop"}]})
    assert await asyncio.to_thread(healthcheck.check, "127.0.0.1", server.port, PLC)
    server_99 = await start_server({"faults": [{"type": "drop"}]}, healthcheck_node=99)
    monkeypatch.setenv("FINS_SIM_PORT", str(server_99.port))
    monkeypatch.setenv("FINS_SIM_HEALTHCHECK_NODE", "99")
    assert await asyncio.to_thread(healthcheck.main) == 0
