# MQTT references

**Implementation:** MQTT 5 publisher using Eclipse Paho MQTT C and QoS 1; MVP 3 adds optional SQLite store-and-forward.

## Primary sources

- [OASIS MQTT Version 5.0 standard](https://docs.oasis-open.org/mqtt/mqtt/v5.0/os/mqtt-v5.0-os.html) — protocol semantics, packet identifiers, sessions, QoS and reason codes.
- [Eclipse Paho MQTT C](https://eclipse.dev/paho/) — library behavior and API.
- [Mosquitto documentation](https://mosquitto.org/documentation/) — broker used in integration testing.

## Project-specific notes

- QoS 1 provides at-least-once packet delivery semantics, **not** exactly-once application processing.
- An uncertain outcome (timeout or crash after PUBACK but before deleting a stored record) can produce a duplicate.
- Store-and-forward preserves original encoded topic and payload, including original timestamps, rather than re-timestamping historical samples.
- Only records committed to SQLite are eligible for the gateway's durability guarantees; direct-mode and unspilled queued points can be lost on crash.

See [MVP 3 design](../../MVP3_STORE_AND_FORWARD_DESIGN.md) and [release notes](../../../RELEASE_NOTES_v0.3.0.md).
