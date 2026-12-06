"""Settings from the environment and the command line."""

import pytest

from fins_simulator.settings import Settings, SettingsError, load


def test_defaults_match_the_gateway_fins_example():
    settings = load([], {})
    assert settings == Settings()
    assert (settings.port, settings.network, settings.node, settings.unit) == (9600, 0, 10, 0)
    assert (settings.dm_area_words, settings.max_words_per_read) == (32_768, 999)
    assert settings.response_port == 0
    assert settings.scenario == ""


def test_environment_overrides_defaults_and_flags_override_the_environment():
    env = {
        "FINS_SIM_HOST": "127.0.0.1",
        "FINS_SIM_PORT": "19600",
        "FINS_SIM_NETWORK": "3",
        "FINS_SIM_NODE": "42",
        "FINS_SIM_UNIT": "16",
        "FINS_SIM_DM_AREA_WORDS": "65536",
        "FINS_SIM_MAX_WORDS_PER_READ": "500",
        "FINS_SIM_RESPONSE_PORT": "9601",
        "FINS_SIM_TICK_MS": "250",
        "FINS_SIM_SCENARIO": "/tmp/scenario.json",
        "FINS_SIM_SUMMARY_S": "0",
        "FINS_SIM_HEALTHCHECK_NODE": "99",
        "FINS_SIM_LOG_LEVEL": "debug",
        "FINS_SIM_LOG_FORMAT": "text",
    }
    settings = load([], env)
    assert settings == Settings(
        host="127.0.0.1",
        port=19600,
        network=3,
        node=42,
        unit=16,
        dm_area_words=65_536,
        max_words_per_read=500,
        response_port=9601,
        tick_ms=250,
        scenario="/tmp/scenario.json",
        summary_s=0,
        healthcheck_node=99,
        log_level="DEBUG",
        log_format="text",
    )
    overridden = load(["--node", "7", "--port", "0", "--scenario", "", "--log-level", "error"], env)
    assert (overridden.node, overridden.port, overridden.scenario, overridden.log_level) == (
        7,
        0,
        "",
        "ERROR",
    )
    assert overridden.network == 3  # untouched settings keep the environment


def test_empty_environment_values_mean_the_default():
    assert load([], {"FINS_SIM_PORT": "", "FINS_SIM_NODE": ""}) == Settings()


@pytest.mark.parametrize(
    ("argv", "env"),
    [
        ([], {"FINS_SIM_PORT": "abc"}),
        (["--port", "x"], {}),
        (["--port", "70000"], {}),
        (["--host", ""], {}),
        (["--network", "128"], {}),
        (["--node", "0"], {}),
        (["--node", "255"], {}),
        (["--unit", "256"], {}),
        (["--dm-area-words", "0"], {}),
        (["--dm-area-words", "65537"], {}),
        (["--max-words-per-read", "0"], {}),
        (["--max-words-per-read", "1000"], {}),
        (["--response-port", "-1"], {}),
        (["--tick-ms", "50"], {}),
        (["--summary-s", "-1"], {}),
        (["--healthcheck-node", "255"], {}),
        (["--healthcheck-node", "10"], {}),  # the PLC's own node
        (["--node", "30", "--healthcheck-node", "30"], {}),
        (["--log-format", "xml"], {}),
        (["--log-level", "trace"], {}),
        (["--unknown"], {}),
    ],
)
def test_rejects_invalid_settings(argv, env):
    with pytest.raises(SettingsError):
        load(argv, env)


def test_usage_errors_keep_their_message():
    with pytest.raises(SettingsError, match="unrecognized arguments: --unknown"):
        load(["--unknown"], {})


def test_help_exits_successfully(capsys):
    with pytest.raises(SystemExit) as exit_info:
        load(["--help"], {})
    assert exit_info.value.code == 0
    assert "--response-port" in capsys.readouterr().out


def test_automatic_health_check_node_avoids_the_plc_node():
    assert Settings().effective_healthcheck_node == 254
    assert Settings(node=254).effective_healthcheck_node == 253
    assert Settings(healthcheck_node=99).effective_healthcheck_node == 99
