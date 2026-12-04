# Engineering protocol references

This directory holds implementation-oriented notes and source indexes for technologies used by Industrial Edge Gateway. It is **not** a replacement for a vendor specification, a claim of protocol certification, or a repository of redistributed vendor PDFs.

## Conventions

- Prefer official, versioned specifications and permanent manufacturer documentation links.
- Record the document number, revision (if known), source URL, what was independently verified, and what remains unverified.
- Distinguish **normative source facts**, **field observations**, and **project implementation decisions**.
- Keep independently written examples and deterministic test vectors alongside the protocol notes.
- Do not commit proprietary PLC projects, site-specific register maps, IP addresses, network diagrams or production captures.
- Do not redistribute manufacturer manuals without permission. Download approved copies separately for offline use.
- When a vendor document contradicts a project note, the vendor document governs; open an issue to resolve the discrepancy.

## Technology index

| Technology | Reference | Project status |
| --- | --- | --- |
| Omron FINS/UDP | [omron-fins](omron-fins/README.md) | MVP 4 in progress: read-only DM acquisition implemented and configurable (`fins:`), **not yet tested against a real PLC** ([design](../MVP4_FINS_DESIGN.md)) |
| Mitsubishi SLMP / MC Protocol | [mitsubishi-slmp](mitsubishi-slmp/README.md) | MVP 5 in progress: read-only D-register acquisition over SLMP 3E binary/TCP, configurable (`slmp:`), integrated into the runtime and validated end to end against a PLC simulator, delivery-audited (all 5 steps), **not tested against a real PLC** ([design](../MVP5_SLMP_DESIGN.md)) |
| Modbus TCP | [modbus](modbus/README.md) | Implemented in MVP 2 |
| OPC UA | [opcua](opcua/README.md) | Implemented in MVP 1 |
| MQTT 5 | [mqtt](mqtt/README.md) | Publisher implemented in MVP 1 |
| SQLite | [sqlite](sqlite/README.md) | Store-and-forward implemented in MVP 3 |

