# ADR-004: Split telemetry encoding from publishing in the output abstraction

## Status
Accepted (MVP 3 design review; implemented in MVP 3 step 2, see
`docs/MVP3_STORE_AND_FORWARD_DESIGN.md`)

## Context

MVP 3 adds store-and-forward: when the MQTT broker is unreachable, or a publish fails in a
retryable way, telemetry is written to a local SQLite store (`SqliteMessageStore`) and published
later, oldest first, including after a gateway restart.

A replayed message must be byte-identical to what would have been published originally: same
topic, same JSON, original source and edge timestamps. The store holds opaque
`topic + payload` bytes and must stay protocol-neutral.

Today `ITelemetryPublisher::publish(const TelemetryPoint&)` both encodes (MQTT topic from prefix,
asset and tag; compact JSON payload) and sends. The runtime never sees the bytes, so it cannot
store them. ADR-002 keeps protocol-specific knowledge (topic rules, JSON layout) out of the
gateway core.

## Decision

Extend `ITelemetryPublisher` with two protocol-neutral operations that use strings only:

- `encode(const TelemetryPoint&) const` returns `EncodeResult`: either an `EncodedMessage`
  (`destination`, `payload`), or a non-empty `error`, which means the point can never be
  published (treated as `InvalidPoint`, `Permanent`). It is deterministic, does no I/O, does not
  depend on the connection, and can be called before `start()` and after `stop()`.
- `publish_encoded(std::string_view destination, std::string_view payload)` returns
  `PublishResult` with the same contract as `publish()`. A destination or payload that can never
  be published (e.g. not a valid MQTT topic name) gives `InvalidPoint`, `Permanent`.

`publish(const TelemetryPoint&)` stays a pure virtual function, specified as `encode()` followed
by `publish_encoded()`. For `MqttPublisher`, `destination` is the topic name and `payload` the
compact JSON document. The runtime stores `destination` as the store's `topic` and replays it
with `publish_encoded()`. It never rebuilds a `TelemetryPoint` from stored JSON.

## Alternatives considered

- **Store the domain point and republish it with `publish()`.** Needs a JSON-to-`TelemetryPoint`
  parser. It is not byte-identical across versions, loses the integer/double distinction of
  JSON numbers, and re-derives the topic from the current configuration. Rejected.
- **Let the runtime build topics and payloads (`mqtt::detail::make_topic`, `encode_payload`).**
  Moves MQTT topic rules into the core, against ADR-002. Rejected.
- **Separate `ITelemetryEncoder` and byte-level `IMessageSink` interfaces.** Cleaner single
  responsibilities, but the encoder and the sink must agree on configuration (topic prefix,
  limits). That means two objects that must be built consistently, and more wiring for the same
  result. It can be revisited for Sparkplug B, where encoding becomes stateful.
- **Make `publish()` non-virtual (a template method over the two new functions).** Forces every
  existing mock expectation on `publish()` to change, although the runtime keeps using
  `publish()` when persistence is disabled. Rejected for MVP 3.
- **Default implementations in the interface.** Would allow an implementation that silently
  cannot store or replay. Rejected: all three operations are pure virtual.

## Consequences

### Positive
- byte-identical replay, including source and edge timestamps
- the store and the runtime stay protocol-neutral (strings only)
- encoding errors are detected before a message is stored, so nothing unpublishable is persisted
- the existing `publish()` path, its mocks and tests remain unchanged

### Negative
- source-incompatible for out-of-tree `ITelemetryPublisher` implementations (in-tree:
  `MqttPublisher` and the test mock only)
- two ways to publish must stay equivalent; tests pin `publish(p)` to
  `publish_encoded(encode(p))`
- a stored backlog is bound to the encoding and topic that were current when it was written: a
  later change of `topic_prefix` or of the payload format does not apply to it
