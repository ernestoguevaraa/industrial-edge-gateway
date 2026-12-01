# Modbus TCP references

**Implementation:** MVP 2, read-oriented acquisition via libmodbus 3.1.10 and the gateway's own transport-independent decoder.

## Primary sources

- [Modbus Application Protocol Specification V1.1b3](https://modbus.org/docs/Modbus_Application_Protocol_V1_1b3.pdf) — data model and function codes.
- [Modbus Messaging on TCP/IP Implementation Guide V1.0b](https://modbus.org/docs/Modbus_Messaging_Implementation_Guide_V1_0b.pdf) — MBAP header, transaction IDs, transport behavior.
- [libmodbus documentation](https://libmodbus.org/reference/) — library behavior; inspect version-specific implementation where needed.

## Project-specific notes

The implementation supports read functions 01–04, grouped reads, a YAML mapping from registers to points, decoding and reconnect/backoff. See [architecture](../../ARCHITECTURE.md) and the source under `gateway/src/modbus/`.

Modbus TCP responses and reads do not inherently prove that a sensor measurement is fresh. The gateway's Modbus `source_timestamp` is null and its `edge_timestamp` is the receipt time. Device-specific status/heartbeat diagnostics require a separate register map. Do not conflate a successful TCP connection with a valid response to a read request.
