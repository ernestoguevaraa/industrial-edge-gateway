# Omron FINS/UDP — reference index (MVP 4 candidate)

**Status:** engineering reference. The gateway at v0.3.0 does **not** implement FINS; MVP 4 (unreleased) adds read-only FINS/UDP DM acquisition, configured by the `fins:` section (not tested against a real PLC), see [MVP4_FINS_DESIGN.md](../../MVP4_FINS_DESIGN.md). Proposed MVP 4 scope: read-only FINS/UDP, Omron CJ2H/CJ2M built-in Ethernet ports, DM word reads (no PLC memory writes).

## Primary vendor sources

| Source | Reference / scope | Official link |
| --- | --- | --- |
| Omron Communications Commands Reference Manual | **W342-E1-18**, sections 5-1, 5-2, 5-3-2 (Memory Area Read 01 01), 5-1-3 (end codes) | [W342 PDF](https://assets.omron.eu/downloads/latest/manual/en/w342_cs_cj_cp_nsj_communications_commands_reference_manual_en.pdf) |
| Omron CS/CJ-series EtherNet/IP Units Operation Manual | **W465-E1-14**, FINS/UDP, built-in CJ2 Ethernet port, address pairing, configurable UDP port | [W465 PDF](https://files.omron.eu/downloads/latest/manual/en/w465_cs_cj-series_ethernet_ip_units_operation_manual_en.pdf) |
| Omron Ethernet Units Operation Manual | **W421-E1-04**, reference for CJ1W-ETN21/CS1W-ETN21; do **not** assume settings transfer unchanged to CJ2 built-in ports | [W421 PDF](https://assets.omron.eu/downloads/latest/manual/en/w421_cj1w-etn21_cs1w-etn21_ethernet_units_-_construction_of_applications_operation_manual_en.pdf) |

Manual issue numbers are those consulted when these notes were prepared (2026-12-01); the vendor's `latest` URLs may subsequently serve newer revisions. Confirm the exact CPU model, unit firmware, routing and port settings against the installed equipment.

## Project notes

- [FINS_UDP_PROTOCOL.md](FINS_UDP_PROTOCOL.md): FINS header, UDP transport, routing, request/response correlation and safety
- [MEMORY_AREA_READ.md](MEMORY_AREA_READ.md): read-only command 01 01, DM word addressing, decoding
- [ERROR_CODES.md](ERROR_CODES.md): error classification and handling without guessing codes
- [TEST_VECTORS.md](TEST_VECTORS.md): **synthetic** packet bytes and negative test cases

## Evidence / verification status

| Item | Evidence | Confidence |
| --- | --- | --- |
| FINS/UDP on Ethernet port | Omron W465 | Documented |
| DM word area `0x82`, command `01 01` | Omron W342 | Documented |
| Read-only UDP/9600 Python proof of concept | User's CJ2H plant test, separate from repository | Field-observed; actual PLC output and map not included |
| Last IP octet equals node address | Used by field script | **Deployment assumption only**, not universal |
| Actual CJ2H/CJ2M DM register meanings | Requires PLC program/register map | **Unknown** |
| Gateway interoperability, retries and failure behavior | Implemented in MVP 4 (unreleased); tested against in-process fakes and, end to end, against the project's Python FINS/UDP simulator (`fins-simulator/`, built from these notes) | **Not verified against a real PLC** |

The field script uses Python's `socket` and `struct`; it assumes the local and remote FINS node numbers are the last octets of their IP addresses. A production implementation must make FINS addresses configurable and validate replies rigorously. Do not include real PLC IPs, a plant-specific register map or a raw field capture in the public repository.

## Scope guard

No memory writes (`01 02`), operating-mode changes, forced bits, arbitrary FINS command execution, or indiscriminate scans. Confirm approved polling rates and network permissions before connecting to production equipment.
