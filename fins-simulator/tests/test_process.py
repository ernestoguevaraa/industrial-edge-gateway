"""`python -m fins_simulator` as a process: signals, scenario reload and exit codes."""

from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

import pytest

from fins_simulator.client import read_dm
from fins_simulator.protocol import FinsAddress

SIMULATOR_SRC = Path(__file__).resolve().parents[1] / "src"
PLC = FinsAddress(0, 10, 0)
GATEWAY = FinsAddress(0, 20, 0)
HEALTH_PROBE = FinsAddress(0, 254, 0)


def free_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def environment(**variables: str) -> dict[str, str]:
    env = {key: value for key, value in os.environ.items() if not key.startswith("FINS_SIM_")}
    return env | {"PYTHONPATH": str(SIMULATOR_SRC), "PYTHONUNBUFFERED": "1"} | variables


def run(module: str, *args: str, **variables: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-m", module, *args],
        env=environment(**variables),
        capture_output=True,
        text=True,
        timeout=30,
    )


class Simulator:
    """The simulator as a child process, JSON logs collected from stdout."""

    def __init__(self, *args: str, plc: FinsAddress = PLC, **variables: str) -> None:
        self.port = free_udp_port()
        self.plc = plc
        self.process = subprocess.Popen(
            [
                sys.executable,
                "-m",
                "fins_simulator",
                "--host",
                "127.0.0.1",
                "--port",
                str(self.port),
                *args,
            ],
            env=environment(**variables),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        self.output = ""

    def read(
        self, start: int, count: int = 1, timeout_s: float = 1.0, gateway: FinsAddress = GATEWAY
    ):
        return read_dm(
            "127.0.0.1", self.port, start, count, plc=self.plc, gateway=gateway, timeout_s=timeout_s
        )

    def wait_ready(self) -> None:
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            assert self.process.poll() is None, self.process.communicate()[0]
            try:
                # From the health check node: never faulted, so the scenario stays untouched.
                self.read(0, timeout_s=0.2, gateway=HEALTH_PROBE)
                return
            except TimeoutError:
                continue
        raise AssertionError("simulator did not answer")

    def send(self, signum: int) -> None:
        self.process.send_signal(signum)

    def stop(self, signum: int | None = signal.SIGTERM) -> int:
        """Sends `signum` (None: none, the process is expected to exit by itself) and reaps."""
        if signum is not None and self.process.poll() is None:
            self.process.send_signal(signum)
        try:
            self.output, _ = self.process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.output, _ = self.process.communicate()
        return self.process.returncode

    def events(self) -> list[dict]:
        return [json.loads(line) for line in self.output.splitlines() if line.startswith("{")]


@pytest.fixture
def simulator():
    started: list[Simulator] = []

    def start(*args: str, plc: FinsAddress = PLC, **variables: str) -> Simulator:
        sim = Simulator(*args, plc=plc, **variables)
        started.append(sim)
        sim.wait_ready()
        return sim

    yield start
    for sim in started:
        if sim.process.poll() is None:
            sim.process.kill()
            sim.process.communicate()


def wait_for(predicate, timeout_s: float = 5.0) -> None:
    deadline = time.monotonic() + timeout_s
    while not predicate():
        assert time.monotonic() < deadline, "condition not reached"
        time.sleep(0.05)


def test_sigterm_stops_cleanly_with_json_lifecycle_logs(simulator):
    sim = simulator()
    assert sim.read(29001, 2).words == (1, 1500)
    assert sim.stop() == 0
    events = sim.events()
    assert next(event["event"] for event in events) == "started"
    assert events[-1]["event"] == "stopped"
    assert events[-1]["answered"] == 1 and events[-1]["health"] >= 1  # readiness probes
    assert events[-1]["component"] == "fins-simulator"
    assert events[0]["plc"] == "0.10.0" and events[0]["endpoint"] == f"127.0.0.1:{sim.port}"


def test_sigint_stops_cleanly(simulator):
    sim = simulator()
    assert sim.stop(signal.SIGINT) == 0
    assert sim.events()[-1]["event"] == "stopped"


def test_environment_configures_the_plc_address(simulator):
    sim = simulator(plc=FinsAddress(0, 30, 0), FINS_SIM_NODE="30", FINS_SIM_LOG_FORMAT="text")
    assert sim.read(29001).words == (1,)
    with pytest.raises(TimeoutError):  # node 10 is not this PLC
        read_dm("127.0.0.1", sim.port, 29001, 1, plc=PLC, gateway=GATEWAY, timeout_s=0.3)
    assert sim.stop() == 0
    assert "request_ignored" in sim.output and "destination_mismatch" in sim.output


def test_sighup_reloads_the_scenario_and_keeps_it_when_the_new_file_is_invalid(simulator, tmp_path):
    scenario = tmp_path / "scenario.json"
    scenario.write_text(
        json.dumps(
            {"description": "first", "faults": [{"type": "end_code", "end_code": "0x1103"}]}
        ),
        encoding="utf-8",
    )
    sim = simulator("--scenario", str(scenario))
    assert sim.read(29001).end_code == 0x1103

    scenario.write_text('{"faults": [{"type": "end_code"}]}', encoding="utf-8")  # invalid
    sim.send(signal.SIGHUP)
    time.sleep(0.3)
    assert sim.read(29001).end_code == 0x1103

    scenario.write_text(
        json.dumps({"description": "second", "memory": {"29001": 77}}), encoding="utf-8"
    )
    sim.send(signal.SIGHUP)
    wait_for(lambda: sim.read(29001).end_code == 0)
    assert sim.read(29001).words == (77,)
    assert sim.stop() == 0
    events = sim.events()
    loaded = [event["description"] for event in events if event["event"] == "scenario_loaded"]
    assert loaded == ["first", "second"]
    failed = [event for event in events if event["event"] == "scenario_reload_failed"]
    assert len(failed) == 1 and "end_code: required" in failed[0]["error"]


def test_sighup_without_a_scenario_file_is_reported(simulator):
    sim = simulator()
    sim.send(signal.SIGHUP)
    time.sleep(0.3)
    assert sim.read(29001).end_code == 0
    assert sim.stop() == 0
    assert any(event["event"] == "scenario_reload_skipped" for event in sim.events())


def test_bundled_scenario_in_the_environment(simulator):
    scenarios = Path(__file__).resolve().parents[1] / "scenarios"
    sim = simulator(FINS_SIM_SCENARIO=str(scenarios / "end-codes.json"))
    assert sim.read(29001, 8).end_code == 0
    assert sim.read(29010, 4).end_code == 0x1103
    assert sim.stop() == 0


@pytest.mark.parametrize(
    ("args", "variables", "message"),
    [
        (["--node", "255"], {}, "node must be in 1..254"),
        ([], {"FINS_SIM_PORT": "nine"}, "FINS_SIM_PORT must be an integer"),
        (["--scenario", "/nonexistent/scenario.json"], {}, "cannot read"),
        (["--bogus"], {}, "unrecognized arguments"),
    ],
)
def test_invalid_configuration_exits_with_code_2(args, variables, message):
    completed = run("fins_simulator", *args, **variables)
    assert completed.returncode == 2
    assert message in completed.stderr


def test_invalid_scenario_file_exits_with_code_2(tmp_path):
    scenario = tmp_path / "bad.json"
    scenario.write_text('{"faults": [{"type": "drop", "evry": 2}]}', encoding="utf-8")
    completed = run("fins_simulator", "--scenario", str(scenario))
    assert completed.returncode == 2
    assert "unknown key(s) evry" in completed.stderr


def test_port_in_use_exits_with_code_1():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as busy:
        busy.bind(("127.0.0.1", 0))
        port = busy.getsockname()[1]
        completed = run("fins_simulator", "--host", "127.0.0.1", "--port", str(port))
    assert completed.returncode == 1
    assert '"event": "startup_failed"' in completed.stdout


def test_help_exits_with_code_0():
    completed = run("fins_simulator", "--help")
    assert completed.returncode == 0 and "FINS_SIM" not in completed.stderr
    assert "--scenario" in completed.stdout


def test_probe_client_exit_codes(simulator, tmp_path):
    scenario = tmp_path / "scenario.json"
    scenario.write_text(
        json.dumps({"faults": [{"type": "end_code", "end_code": "0x1103", "dm_start": 100}]}),
        encoding="utf-8",
    )
    sim = simulator("--scenario", str(scenario))
    ok = run("fins_simulator.client", "--port", str(sim.port), "29001", "2")
    assert ok.returncode == 0
    assert json.loads(ok.stdout) == {"end_code": "0x0000", "words": [1, 1500]}
    end_code = run("fins_simulator.client", "--port", str(sim.port), "100")
    assert end_code.returncode == 3 and json.loads(end_code.stdout)["end_code"] == "0x1103"
    silent = run(
        "fins_simulator.client",
        "--port",
        str(sim.port),
        "--plc-node",
        "11",
        "--timeout-s",
        "0.2",
        "0",
    )
    assert silent.returncode == 1 and "error" in json.loads(silent.stdout)
    invalid = run("fins_simulator.client", "--port", str(sim.port), "0", "1000")
    assert invalid.returncode == 2
    assert sim.stop() == 0


def test_health_probes_do_not_consume_the_scenario_of_the_gateway(simulator):
    # Regression: Docker probes the container until it is healthy before the gateway starts.
    # With misrouted.json those probes used to consume every fault rule, so the gateway saw none.
    scenarios = Path(__file__).resolve().parents[1] / "scenarios"
    sim = simulator(FINS_SIM_SCENARIO=str(scenarios / "misrouted.json"))
    for _ in range(12):  # more probes than the scenario has faults
        probe = run("fins_simulator.healthcheck", FINS_SIM_PORT=str(sim.port))
        assert probe.returncode == 0
    with pytest.raises(TimeoutError):  # the gateway's first read still gets a wrong SID
        sim.read(29001, timeout_s=0.5)
    assert sim.stop() == 0
    stopped = sim.events()[-1]
    assert stopped["faults_applied"]["sid"] == 1
    assert stopped["health"] >= 12
