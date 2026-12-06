"""Container health check: performs a real FINS Memory Area Read of D0 (one word).

Exit code 0 when the simulator answers with end code 0x0000, 1 otherwise. It uses the
simulator's own settings (FINS_SIM_*) and sends from the health check node
(FINS_SIM_HEALTHCHECK_NODE; automatic: 254, or 253 if the PLC is node 254), whose requests the
simulator never faults: the check reports whether the simulator serves, whatever the active
scenario. With FINS_SIM_RESPONSE_PORT set, it receives on that port; this cannot work when the
response port equals FINS_SIM_PORT inside the same container (the simulator owns that port), so
disable the health check in that configuration.
"""

from __future__ import annotations

import os
import sys

from fins_simulator.client import read_dm
from fins_simulator.protocol import FinsAddress
from fins_simulator.settings import effective_healthcheck_node

HEALTHCHECK_SID = 0xEC


def check(
    host: str,
    port: int,
    plc: FinsAddress,
    timeout_s: float = 2.0,
    local_port: int = 0,
    source_node: int = 0,
) -> bool:
    """True if the simulator answers a one-word read of D0 from the health check node."""
    gateway = FinsAddress(plc.network, effective_healthcheck_node(plc.node, source_node), 0)
    result = read_dm(
        host,
        port,
        0,
        1,
        plc=plc,
        gateway=gateway,
        sid=HEALTHCHECK_SID,
        timeout_s=timeout_s,
        local_port=local_port,
    )
    return result.end_code == 0 and len(result.words) == 1


def main() -> int:
    try:
        port = int(os.environ.get("FINS_SIM_PORT") or "9600")
        plc = FinsAddress(
            int(os.environ.get("FINS_SIM_NETWORK") or "0"),
            int(os.environ.get("FINS_SIM_NODE") or "10"),
            int(os.environ.get("FINS_SIM_UNIT") or "0"),
        )
        response_port = int(os.environ.get("FINS_SIM_RESPONSE_PORT") or "0")
        source_node = int(os.environ.get("FINS_SIM_HEALTHCHECK_NODE") or "0")
        healthy = check("127.0.0.1", port, plc, local_port=response_port, source_node=source_node)
        return 0 if healthy else 1
    except (OSError, ValueError):
        return 1


if __name__ == "__main__":
    sys.exit(main())
