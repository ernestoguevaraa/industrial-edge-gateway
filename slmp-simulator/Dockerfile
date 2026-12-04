# syntax=docker/dockerfile:1
#
# Deterministic Mitsubishi SLMP (3E binary, TCP) PLC simulator (demo/test only, never part of the
# gateway image). Standard library only: no third-party runtime dependencies.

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
ENV PATH=/opt/venv/bin:$PATH \
    PYTHONUNBUFFERED=1 \
    PYTHONDONTWRITEBYTECODE=1 \
    SLMP_SIM_HOST=0.0.0.0 \
    SLMP_SIM_PORT=5000 \
    SLMP_SIM_TICK_MS=1000 \
    SLMP_SIM_LOG_LEVEL=INFO \
    SLMP_SIM_LOG_FORMAT=json
USER simulator
EXPOSE 5000

# A real SLMP Device Read of D0, not just a TCP connect.
HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
    CMD ["python", "-m", "slmp_simulator.healthcheck"]

ENTRYPOINT ["python", "-m", "slmp_simulator"]
