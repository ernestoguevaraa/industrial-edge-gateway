"""asyncio SLMP 3E binary TCP server around the deterministic filler model."""

from __future__ import annotations

import asyncio
import contextlib
import logging

from slmp_simulator.model import FillerModel
from slmp_simulator.protocol import (
    HEADER_SIZE,
    FramingError,
    encode_response,
    handle_request,
    parse_header,
)
from slmp_simulator.settings import Settings

log = logging.getLogger("slmp_simulator")

# Bound for closing client connections at shutdown.
SHUTDOWN_TIMEOUT_S = 3.0


class SlmpServer:
    """Serves the model's D registers; the model advances one tick per tick period.

    Any number of TCP connections; requests on one connection are answered strictly in order
    (one response per request, as a PLC does). A byte sequence that is not a 3E binary request
    closes the connection.
    """

    def __init__(self, settings: Settings) -> None:
        self._settings = settings
        self._model = FillerModel()
        self._server: asyncio.Server | None = None
        self._writers: set[asyncio.StreamWriter] = set()
        self._requests = 0
        self._failed_requests = 0
        self._connections = 0
        self._idle_closes = 0

    @property
    def port(self) -> int:
        """The bound port (useful with port 0)."""
        if self._server is None or not self._server.sockets:
            raise RuntimeError("server is not started")
        return int(self._server.sockets[0].getsockname()[1])

    @property
    def requests(self) -> int:
        return self._requests

    @property
    def failed_requests(self) -> int:
        """Requests answered with a nonzero end code."""
        return self._failed_requests

    @property
    def connections(self) -> int:
        """Connections accepted since start."""
        return self._connections

    @property
    def idle_closes(self) -> int:
        """Connections closed by the idle timeout."""
        return self._idle_closes

    @property
    def model(self) -> FillerModel:
        return self._model

    async def start(self) -> None:
        self._server = await asyncio.start_server(
            self._serve_connection, self._settings.host, self._settings.port
        )
        route = self._settings.route
        log.info(
            "listening",
            extra={
                "event": "started",
                "endpoint": f"{self._settings.host}:{self.port}",
                "route": f"{route.network:#04x}/{route.station:#04x}/{route.module_io:#06x}/"
                f"{route.multidrop:#04x}",
                "d_points": self._settings.d_points,
                "tick_ms": self._settings.tick_ms,
                "idle_timeout_ms": self._settings.idle_timeout_ms,
                "response_delay_ms": self._settings.response_delay_ms,
            },
        )

    async def run(self, stop: asyncio.Event) -> None:
        """Advances the model on a fixed tick grid until `stop` is set."""
        loop = asyncio.get_running_loop()
        period = self._settings.tick_ms / 1000.0
        next_tick = loop.time() + period
        while not stop.is_set():
            with contextlib.suppress(TimeoutError):
                await asyncio.wait_for(stop.wait(), timeout=max(0.0, next_tick - loop.time()))
            if stop.is_set():
                break
            self._model.advance()
            next_tick += period

    async def stop(self) -> None:
        """Stops accepting, closes every client connection and waits (bounded) for them."""
        if self._server is None:
            return
        self._server.close()
        for writer in list(self._writers):
            writer.close()
        with contextlib.suppress(TimeoutError):
            await asyncio.wait_for(self._server.wait_closed(), timeout=SHUTDOWN_TIMEOUT_S)
        log.info(
            "stopped",
            extra={
                "event": "stopped",
                "requests": self._requests,
                "failed_requests": self._failed_requests,
                "connections": self._connections,
            },
        )
        self._server = None

    async def _serve_connection(
        self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter
    ) -> None:
        peer = writer.get_extra_info("peername")
        self._writers.add(writer)
        self._connections += 1
        log.info("client connected", extra={"event": "client_connected", "peer": str(peer)})
        settings = self._settings
        idle_timeout = settings.idle_timeout_ms / 1000.0 if settings.idle_timeout_ms else None
        reason = "closed by client"
        try:
            while True:
                try:
                    raw = await asyncio.wait_for(reader.readexactly(HEADER_SIZE), idle_timeout)
                except TimeoutError:
                    self._idle_closes += 1
                    reason = f"idle for {settings.idle_timeout_ms} ms"
                    break
                header = parse_header(raw)
                body = await reader.readexactly(header.data_length)
                response = handle_request(
                    header, body, settings.route, settings.d_points, self._model.read
                )
                self._requests += 1
                if response.end_code != 0:
                    self._failed_requests += 1
                    log.warning(
                        "request failed",
                        extra={
                            "event": "request_failed",
                            "peer": str(peer),
                            "end_code": f"0x{response.end_code:04X}",
                        },
                    )
                if settings.response_delay_ms:
                    await asyncio.sleep(settings.response_delay_ms / 1000.0)
                writer.write(encode_response(header.route, response))
                await writer.drain()
        except asyncio.IncompleteReadError:
            pass
        except FramingError as error:
            reason = f"invalid frame: {error}"
        except (ConnectionError, OSError) as error:
            reason = f"connection error: {error}"
        finally:
            self._writers.discard(writer)
            writer.close()
            with contextlib.suppress(ConnectionError, OSError):
                await writer.wait_closed()
            log.info(
                "client disconnected",
                extra={"event": "client_disconnected", "peer": str(peer), "reason": reason},
            )
