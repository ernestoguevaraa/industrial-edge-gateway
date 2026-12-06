# syntax=docker/dockerfile:1
#
# Deterministic Omron FINS/UDP PLC simulator (demo and tests only, never part of the gateway image).
# Standard library only: no third-party runtime dependencies.

FROM python:3.12-slim AS builder
WORKDIR /build
RUN python -m venv /opt/venv
ENV PATH=/opt/venv/bin:$PATH
COPY pyproject.toml README.md ./
COPY src ./src
RUN pip install --no-cache-dir --no-deps . && pip check

FROM python:3.12-slim
RUN useradd --system --uid 10004 --no-create-home --shell /usr/sbin/nologin simulator
COPY --from=builder /opt/venv /opt/venv
# Example fault scenarios (README.md, "Fault scenarios"); select one with FINS_SIM_SCENARIO.
COPY scenarios /etc/fins-simulator/scenarios
ENV PATH=/opt/venv/bin:$PATH \
    PYTHONUNBUFFERED=1 \
    PYTHONDONTWRITEBYTECODE=1 \
    FINS_SIM_HOST=0.0.0.0 \
    FINS_SIM_PORT=9600 \
    FINS_SIM_NETWORK=0 \
    FINS_SIM_NODE=10 \
    FINS_SIM_UNIT=0 \
    FINS_SIM_TICK_MS=1000 \
    FINS_SIM_SCENARIO= \
    FINS_SIM_HEALTHCHECK_NODE=0 \
    FINS_SIM_LOG_LEVEL=INFO \
    FINS_SIM_LOG_FORMAT=json
USER simulator
EXPOSE 9600/udp

# A real FINS Memory Area Read (D0, one word), not just a socket check.
HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
    CMD ["python", "-m", "fins_simulator.healthcheck"]

ENTRYPOINT ["python", "-m", "fins_simulator"]
