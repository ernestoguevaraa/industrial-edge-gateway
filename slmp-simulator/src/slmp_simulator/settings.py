"""Runtime settings from environment variables, overridable on the command line."""

from __future__ import annotations

import argparse
import os
from dataclasses import dataclass
from typing import Mapping, Sequence

from slmp_simulator.protocol import Route

LOG_LEVELS = ("DEBUG", "INFO", "WARNING", "ERROR")
LOG_FORMATS = ("json", "text")
MAX_D_POINTS = 1 << 24


class SettingsError(ValueError):
    pass


@dataclass(frozen=True)
class Settings:
    host: str = "0.0.0.0"
    # Unprivileged default; SLMP itself has no standard port (the PLC's open settings define it).
    port: int = 5000
    tick_ms: int = 1000
    # Number of D registers (D0..D(d_points-1)); reads beyond answer END_ADDRESS_OUT_OF_RANGE.
    d_points: int = 8000
    # The request destination this simulated station serves (own station by default).
    network: int = 0x00
    station: int = 0xFF
    module_io: int = 0x03FF
    multidrop: int = 0x00
    # Close a connection that sent no request for this long (0 = never), like a PLC's alive
    # check / no-communication timeout.
    idle_timeout_ms: int = 0
    # Delay before every response (0 = none), e.g. to provoke client timeouts.
    response_delay_ms: int = 0
    log_level: str = "INFO"
    log_format: str = "json"

    @property
    def route(self) -> Route:
        return Route(self.network, self.station, self.module_io, self.multidrop)

    def validate(self) -> "Settings":
        if not self.host:
            raise SettingsError("host must not be empty")
        if not 0 <= self.port <= 65535:
            raise SettingsError(f"port must be in 0..65535, got {self.port}")
        if not 100 <= self.tick_ms <= 60_000:
            raise SettingsError(f"tick must be in 100..60000 ms, got {self.tick_ms}")
        if not 1 <= self.d_points <= MAX_D_POINTS:
            raise SettingsError(f"d points must be in 1..{MAX_D_POINTS}, got {self.d_points}")
        for name, value, limit in (
            ("network", self.network, 0xFF),
            ("station", self.station, 0xFF),
            ("module I/O", self.module_io, 0xFFFF),
            ("multidrop", self.multidrop, 0xFF),
        ):
            if not 0 <= value <= limit:
                raise SettingsError(f"{name} must be in 0..{limit}, got {value}")
        if not 0 <= self.idle_timeout_ms <= 3_600_000:
            raise SettingsError(f"idle timeout must be in 0..3600000 ms, got {self.idle_timeout_ms}")
        if not 0 <= self.response_delay_ms <= 60_000:
            raise SettingsError(
                f"response delay must be in 0..60000 ms, got {self.response_delay_ms}"
            )
        if self.log_level not in LOG_LEVELS:
            raise SettingsError(f"log level must be one of {', '.join(LOG_LEVELS)}")
        if self.log_format not in LOG_FORMATS:
            raise SettingsError(f"log format must be one of {', '.join(LOG_FORMATS)}")
        return self


def _number(text: str) -> int:
    """Decimal or 0x-prefixed hexadecimal."""
    return int(text, 0)


def _int(environ: Mapping[str, str], name: str, default: int) -> int:
    text = environ.get(name)
    if text is None:
        return default
    try:
        return _number(text)
    except ValueError:
        raise SettingsError(f"{name} must be an integer, got {text!r}") from None


def load(argv: Sequence[str] | None = None, environ: Mapping[str, str] | None = None) -> Settings:
    env = os.environ if environ is None else environ
    d = Settings
    defaults = Settings(
        host=env.get("SLMP_SIM_HOST", d.host),
        port=_int(env, "SLMP_SIM_PORT", d.port),
        tick_ms=_int(env, "SLMP_SIM_TICK_MS", d.tick_ms),
        d_points=_int(env, "SLMP_SIM_D_POINTS", d.d_points),
        network=_int(env, "SLMP_SIM_NETWORK", d.network),
        station=_int(env, "SLMP_SIM_STATION", d.station),
        module_io=_int(env, "SLMP_SIM_MODULE_IO", d.module_io),
        multidrop=_int(env, "SLMP_SIM_MULTIDROP", d.multidrop),
        idle_timeout_ms=_int(env, "SLMP_SIM_IDLE_TIMEOUT_MS", d.idle_timeout_ms),
        response_delay_ms=_int(env, "SLMP_SIM_RESPONSE_DELAY_MS", d.response_delay_ms),
        log_level=env.get("SLMP_SIM_LOG_LEVEL", d.log_level).upper(),
        log_format=env.get("SLMP_SIM_LOG_FORMAT", d.log_format),
    )
    parser = argparse.ArgumentParser(prog="slmp-simulator", exit_on_error=False)
    parser.add_argument("--host", default=defaults.host)
    parser.add_argument("--port", type=_number, default=defaults.port)
    parser.add_argument("--tick-ms", type=_number, default=defaults.tick_ms)
    parser.add_argument("--d-points", type=_number, default=defaults.d_points)
    parser.add_argument("--network", type=_number, default=defaults.network)
    parser.add_argument("--station", type=_number, default=defaults.station)
    parser.add_argument("--module-io", type=_number, default=defaults.module_io)
    parser.add_argument("--multidrop", type=_number, default=defaults.multidrop)
    parser.add_argument("--idle-timeout-ms", type=_number, default=defaults.idle_timeout_ms)
    parser.add_argument("--response-delay-ms", type=_number, default=defaults.response_delay_ms)
    parser.add_argument("--log-level", default=defaults.log_level, type=str.upper)
    parser.add_argument("--log-format", default=defaults.log_format)
    try:
        args = parser.parse_args(argv)
    except (argparse.ArgumentError, SystemExit) as error:
        raise SettingsError(str(error)) from None
    return Settings(
        host=args.host,
        port=args.port,
        tick_ms=args.tick_ms,
        d_points=args.d_points,
        network=args.network,
        station=args.station,
        module_io=args.module_io,
        multidrop=args.multidrop,
        idle_timeout_ms=args.idle_timeout_ms,
        response_delay_ms=args.response_delay_ms,
        log_level=args.log_level,
        log_format=args.log_format,
    ).validate()
