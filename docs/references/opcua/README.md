# OPC UA references

**Implementation:** MVP 1, via open62541 1.4.x and `IAcquisitionSource`.

## Primary sources

- [OPC Foundation specifications](https://reference.opcfoundation.org/) — authoritative, part/version-specific OPC UA specifications.
- [OPC UA Part 4 — Services](https://reference.opcfoundation.org/Core/Part4/) — subscriptions, monitored items and services.
- [OPC UA Part 8 — Data Access](https://reference.opcfoundation.org/Core/Part8/) — data semantics and quality/status.
- [open62541 documentation](https://www.open62541.org/doc/current/) — implementation reference; match documentation to pinned dependency version.

## Project-specific notes

The gateway preserves source timestamps where supplied, native status and mapped quality (Good/Uncertain/Bad), and adds an edge receipt timestamp. See [architecture](../../ARCHITECTURE.md).

A source timestamp may remain unchanged for a legitimate steady signal. A communication reconnection does not, by itself, establish measurement freshness; treat freshness as a point-/device-specific concern.
