"""The asyncio server over real TCP connections on 127.0.0.1."""

import asyncio
import os
import signal
import struct
import subprocess
import sys
import time
from pathlib import Path

from slmp_simulator.healthcheck import check
from slmp_simulator.protocol import OWN_STATION, Route, encode_device_read_request
from slmp_simulator.server import SlmpServer
from slmp_simulator.settings import Settings

SIMULATOR_SRC = Path(__file__).resolve().parents[1] / "src"


async def started(**overrides) -> SlmpServer:
    settings = Settings(host="127.0.0.1", port=0, tick_ms=100, **overrides).validate()
    server = SlmpServer(settings)
    await server.start()
    return server


async def read(writer, reader, head: int, points: int, route: Route = OWN_STATION):
    """(end_code, data) of one Device Read; the response routing must echo the request."""
    writer.write(encode_device_read_request(route, head, points))
    await writer.drain()
    header = await reader.readexactly(9)
    assert header[:2] == b"\xd0\x00"
    assert header[2:7] == route.encode()
    (length,) = struct.unpack_from("<H", header, 7)
    body = await reader.readexactly(length)
    (end_code,) = struct.unpack_from("<H", body)
    return end_code, body[2:]


async def test_serves_d_registers_and_keeps_the_connection_after_an_end_code():
    server = await started()
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    try:
        end_code, data = await read(writer, reader, 100, 2)
        assert end_code == 0
        assert struct.unpack("<2H", data) == (2, 0xFF83)
        end_code, info = await read(writer, reader, 8000, 1)
        assert end_code == 0xC056
        assert len(info) == 9
        end_code, _ = await read(writer, reader, 400, 1)  # same connection still works
        assert end_code == 0
        assert server.requests == 3
        assert server.failed_requests == 1
        assert server.connections == 1
    finally:
        writer.close()
        await server.stop()


async def test_answers_requests_sent_in_one_segment_in_order():
    server = await started()
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    try:
        writer.write(
            encode_device_read_request(Route(), 100, 1) + encode_device_read_request(Route(), 101, 1)
        )
        await writer.drain()
        first = await reader.readexactly(13)
        second = await reader.readexactly(13)
        assert first[-2:] == struct.pack("<H", 2)
        assert second[-2:] == struct.pack("<H", 0xFF83)
    finally:
        writer.close()
        await server.stop()


async def test_the_model_advances_once_per_tick():
    server = await started()
    stop = asyncio.Event()
    runner = asyncio.create_task(server.run(stop))
    await asyncio.sleep(0.55)
    stop.set()
    await runner
    await server.stop()
    assert 4 <= server.model.tick <= 6


async def test_idle_timeout_closes_quiet_connections():
    server = await started(idle_timeout_ms=150)
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    try:
        assert (await read(writer, reader, 100, 1))[0] == 0
        assert await asyncio.wait_for(reader.read(), timeout=2) == b""  # EOF after ~150 ms
        assert server.idle_closes == 1
    finally:
        writer.close()
        await server.stop()


async def test_response_delay():
    server = await started(response_delay_ms=200)
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    try:
        started_at = time.monotonic()
        assert (await read(writer, reader, 100, 1))[0] == 0
        assert time.monotonic() - started_at >= 0.19
    finally:
        writer.close()
        await server.stop()


async def test_configured_route_is_served_and_others_are_refused():
    routed = Route(0x01, 0x02, 0x03E0, 0x00)
    server = await started(network=1, station=2, module_io=0x03E0)
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    try:
        assert (await read(writer, reader, 100, 1, routed))[0] == 0
        assert (await read(writer, reader, 100, 1))[0] == 0x4A01
    finally:
        writer.close()
        await server.stop()


async def test_closes_the_connection_on_a_non_slmp_frame():
    server = await started()
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    writer.write(b"500000FF03FF00000C0010040100000064A8000A00")  # ASCII code
    await writer.drain()
    assert await asyncio.wait_for(reader.read(), timeout=2) == b""
    writer.close()
    await server.stop()


async def test_stop_closes_open_client_connections():
    server = await started()
    reader, writer = await asyncio.open_connection("127.0.0.1", server.port)
    await read(writer, reader, 100, 1)
    await server.stop()
    assert await asyncio.wait_for(reader.read(), timeout=2) == b""  # EOF
    writer.close()


async def test_healthcheck_performs_a_real_read():
    server = await started()
    try:
        assert await asyncio.to_thread(check, "127.0.0.1", server.port)
        assert not await asyncio.to_thread(check, "127.0.0.1", server.port, Route(1, 2, 3, 4))
    finally:
        await server.stop()


def test_process_starts_serves_and_exits_cleanly_on_sigterm(tmp_path):
    env = dict(os.environ, PYTHONPATH=str(SIMULATOR_SRC), PYTHONUNBUFFERED="1")
    process = subprocess.Popen(
        [sys.executable, "-m", "slmp_simulator", "--host", "127.0.0.1", "--port", "0",
         "--log-format", "text"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        line = process.stdout.readline()
        assert "started" in line and "endpoint=127.0.0.1:" in line, line
        port = int(line.split("endpoint=127.0.0.1:")[1].split()[0])
        assert check("127.0.0.1", port)
        process.send_signal(signal.SIGTERM)
        assert process.wait(timeout=10) == 0
        assert "stopped" in process.stdout.read()
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


def test_invalid_settings_exit_with_code_2():
    env = dict(os.environ, PYTHONPATH=str(SIMULATOR_SRC))
    result = subprocess.run(
        [sys.executable, "-m", "slmp_simulator", "--d-points", "0"],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    assert result.returncode == 2
    assert "invalid configuration" in result.stderr
