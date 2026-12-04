"""Runtime settings from environment variables, overridable on the command line."""

from __future__ import annotations

import argparse
import os
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from typing import NoReturn

LOG_LEVELS = ("DEBUG", "INFO", "WARNING", "ERROR")
LOG_FORMATS = ("json", "text")

# Same limits as the gateway's FINS client (docs/MVP4_FINS_DESIGN.md §5): the CJ2 defaults are
# 999 words per Memory Area Read and 32,768 DM words (D0..D32767).
MAX_WORDS_PER_READ_LIMIT = 999
DM_AREA_WORDS_LIMIT = 65_536


class SettingsError(ValueError):
    pass


@dataclass(frozen=True)
class Settings:
    host: str = "0.0.0.0"
    # The usual FINS/UDP port; unprivileged, so the container can run as a non-root user.
    port: int = 9600
    # FINS address of the simulated PLC (DNA/DA1/DA2 of the requests it answers). The defaults
    # match configs/gateway.fins.example.yaml (plc node 10, CPU unit 0, local network 0).
    network: int = 0
    node: int = 10
    unit: int = 0
    dm_area_words: int = 32_768
    max_words_per_read: int = MAX_WORDS_PER_READ_LIMIT
    # 0: answer to the request's source port (the usual case). Nonzero: always answer to this UDP
    # port of the requesting host, like an Ethernet unit configured with a fixed response port.
    response_port: int = 0
    tick_ms: int = 1000
    # Optional JSON fault scenario (README.md, "Fault scenarios"); "" = no faults.
    scenario: str = ""
    # Period of the summary log line; 0 disables it.
    summary_s: int = 60
    # FINS source node of the container health check (healthcheck.py). Its requests are answered
    # normally and never reach the fault rules, so health probes neither fail because of a
    # scenario nor consume its rule counters. 0 = automatic: 254, or 253 if the PLC is node 254.
    healthcheck_node: int = 0
    log_level: str = "INFO"
    log_format: str = "json"

    def validate(self) -> Settings:
        if not self.host:
            raise SettingsError("host must not be empty")
        if not 0 <= self.port <= 65535:
            raise SettingsError(f"port must be in 0..65535, got {self.port}")
        if not 0 <= self.network <= 127:
            raise SettingsError(f"network must be in 0..127, got {self.network}")
        if not 1 <= self.node <= 254:
            raise SettingsError(f"node must be in 1..254, got {self.node}")
        if not 0 <= self.unit <= 255:
            raise SettingsError(f"unit must be in 0..255, got {self.unit}")
        if not 1 <= self.dm_area_words <= DM_AREA_WORDS_LIMIT:
            raise SettingsError(
                f"DM area must be 1..{DM_AREA_WORDS_LIMIT} words, got {self.dm_area_words}"
            )
        if not 1 <= self.max_words_per_read <= MAX_WORDS_PER_READ_LIMIT:
            raise SettingsError(
                f"max words per read must be 1..{MAX_WORDS_PER_READ_LIMIT}, "
                f"got {self.max_words_per_read}"
            )
        if not 0 <= self.response_port <= 65535:
            raise SettingsError(f"response port must be in 0..65535, got {self.response_port}")
        if not 100 <= self.tick_ms <= 60_000:
            raise SettingsError(f"tick must be in 100..60000 ms, got {self.tick_ms}")
        if not 0 <= self.healthcheck_node <= 254:
            raise SettingsError(
                f"health check node must be 0 (automatic) or 1..254, got {self.healthcheck_node}"
            )
        if self.healthcheck_node == self.node:
            raise SettingsError(f"health check node must differ from the PLC node ({self.node})")
        if not 0 <= self.summary_s <= 86_400:
            raise SettingsError(f"summary interval must be in 0..86400 s, got {self.summary_s}")
        if self.log_level not in LOG_LEVELS:
            raise SettingsError(f"log level must be one of {', '.join(LOG_LEVELS)}")
        if self.log_format not in LOG_FORMATS:
            raise SettingsError(f"log format must be one of {', '.join(LOG_FORMATS)}")
        return self

    @property
    def effective_healthcheck_node(self) -> int:
        return effective_healthcheck_node(self.node, self.healthcheck_node)


def effective_healthcheck_node(plc_node: int, configured: int) -> int:
    """The health check's FINS source node: `configured`, or 254 (253 for PLC node 254)."""
    if configured:
        return configured
    return 253 if plc_node == 254 else 254


def _int(environ: Mapping[str, str], name: str, default: int) -> int:
    text = environ.get(name)
    if text is None or text == "":
        return default
    try:
        return int(text)
    except ValueError:
        raise SettingsError(f"{name} must be an integer, got {text!r}") from None


class _Parser(argparse.ArgumentParser):
    """Reports usage errors as SettingsError instead of printing them and exiting."""

    def error(self, message: str) -> NoReturn:
        raise SettingsError(message)


# (attribute, environment variable, flag); every setting has both.
_INT_SETTINGS = (
    ("port", "FINS_SIM_PORT", "--port"),
    ("network", "FINS_SIM_NETWORK", "--network"),
    ("node", "FINS_SIM_NODE", "--node"),
    ("unit", "FINS_SIM_UNIT", "--unit"),
    ("dm_area_words", "FINS_SIM_DM_AREA_WORDS", "--dm-area-words"),
    ("max_words_per_read", "FINS_SIM_MAX_WORDS_PER_READ", "--max-words-per-read"),
    ("response_port", "FINS_SIM_RESPONSE_PORT", "--response-port"),
    ("tick_ms", "FINS_SIM_TICK_MS", "--tick-ms"),
    ("summary_s", "FINS_SIM_SUMMARY_S", "--summary-s"),
    ("healthcheck_node", "FINS_SIM_HEALTHCHECK_NODE", "--healthcheck-node"),
)


def load(argv: Sequence[str] | None = None, environ: Mapping[str, str] | None = None) -> Settings:
    env = os.environ if environ is None else environ
    parser = _Parser(
        prog="fins-simulator",
        description="Deterministic Omron FINS/UDP PLC simulator (read-only DM words).",
        exit_on_error=False,
    )
    parser.add_argument("--host", default=env.get("FINS_SIM_HOST", Settings.host))
    for attribute, variable, flag in _INT_SETTINGS:
        parser.add_argument(
            flag,
            dest=attribute,
            type=int,
            default=_int(env, variable, getattr(Settings, attribute)),
        )
    parser.add_argument("--scenario", default=env.get("FINS_SIM_SCENARIO", Settings.scenario))
    parser.add_argument(
        "--log-level", default=env.get("FINS_SIM_LOG_LEVEL", Settings.log_level), type=str.upper
    )
    parser.add_argument("--log-format", default=env.get("FINS_SIM_LOG_FORMAT", Settings.log_format))
    try:
        args = parser.parse_args(argv)
    except argparse.ArgumentError as error:
        raise SettingsError(str(error)) from None
    return Settings(
        host=args.host,
        port=args.port,
        network=args.network,
        node=args.node,
        unit=args.unit,
        dm_area_words=args.dm_area_words,
        max_words_per_read=args.max_words_per_read,
        response_port=args.response_port,
        tick_ms=args.tick_ms,
        scenario=args.scenario,
        summary_s=args.summary_s,
        healthcheck_node=args.healthcheck_node,
        log_level=args.log_level.upper(),
        log_format=args.log_format,
    ).validate()
