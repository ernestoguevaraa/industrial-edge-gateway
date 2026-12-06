"""Entry point: ``python -m fins_simulator``.

SIGINT/SIGTERM stop the simulator cleanly (exit code 0). SIGHUP reloads the scenario file given
by --scenario / FINS_SIM_SCENARIO; an invalid file is reported and the active scenario is kept.
"""

from __future__ import annotations

import asyncio
import logging
import signal
import sys
from collections.abc import Sequence

from fins_simulator import logging_setup
from fins_simulator import settings as settings_module
from fins_simulator.scenario import Scenario, ScenarioError, load_scenario
from fins_simulator.server import FinsServer
from fins_simulator.settings import Settings, SettingsError

log = logging.getLogger("fins_simulator")


def reload_scenario(server: FinsServer, path: str) -> None:
    if not path:
        log.warning(
            "SIGHUP ignored: no scenario file configured",
            extra={"event": "scenario_reload_skipped"},
        )
        return
    try:
        scenario = load_scenario(path)
    except ScenarioError as error:
        log.error(
            "scenario reload failed; keeping the active scenario",
            extra={"event": "scenario_reload_failed", "error": str(error)},
        )
        return
    server.set_scenario(scenario, source=path)


async def _serve(settings: Settings, scenario: Scenario | None) -> None:
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    server = FinsServer(settings, scenario, scenario_source=settings.scenario)
    for signum in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(signum, stop.set)
    loop.add_signal_handler(signal.SIGHUP, reload_scenario, server, settings.scenario)
    await server.start()
    try:
        await server.run(stop)
    finally:
        await server.stop()


def main(argv: Sequence[str] | None = None) -> int:
    try:
        settings = settings_module.load(argv)
        scenario = load_scenario(settings.scenario) if settings.scenario else None
    except (SettingsError, ScenarioError) as error:
        print(f"fins_simulator: invalid configuration: {error}", file=sys.stderr)
        return 2
    logging_setup.configure(settings.log_level, settings.log_format)
    try:
        asyncio.run(_serve(settings, scenario))
    except OSError as error:
        log.critical(
            "could not open the FINS/UDP endpoint",
            extra={"event": "startup_failed", "port": settings.port, "error": str(error)},
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
