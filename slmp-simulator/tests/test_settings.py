"""Settings from environment variables and command-line flags."""

import pytest

from slmp_simulator.protocol import Route
from slmp_simulator.settings import Settings, SettingsError, load


def test_defaults():
    settings = load([], {})
    assert settings == Settings()
    assert settings.port == 5000
    assert settings.d_points == 8000
    assert settings.route == Route(0x00, 0xFF, 0x03FF, 0x00)
    assert settings.idle_timeout_ms == 0
    assert settings.response_delay_ms == 0


def test_environment_and_flags_with_hex_values():
    settings = load(
        ["--station", "0x02", "--idle-timeout-ms", "500"],
        {"SLMP_SIM_PORT": "5007", "SLMP_SIM_MODULE_IO": "0x03E0", "SLMP_SIM_STATION": "9"},
    )
    assert settings.port == 5007
    assert settings.station == 2  # the flag overrides the environment
    assert settings.module_io == 0x03E0
    assert settings.idle_timeout_ms == 500


@pytest.mark.parametrize(
    ("argv", "environ"),
    [
        (["--port", "65536"], {}),
        (["--d-points", "0"], {}),
        (["--station", "256"], {}),
        (["--module-io", "0x10000"], {}),
        (["--tick-ms", "99"], {}),
        (["--idle-timeout-ms", "-1"], {}),
        (["--response-delay-ms", "60001"], {}),
        (["--log-format", "xml"], {}),
        (["--unknown"], {}),
        ([], {"SLMP_SIM_PORT": "five"}),
    ],
)
def test_rejects_invalid_settings(argv, environ):
    with pytest.raises(SettingsError):
        load(argv, environ)
