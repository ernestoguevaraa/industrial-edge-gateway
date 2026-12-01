# FINS/UDP framing and response correlation

**Applies to:** the proposed read-only Omron CJ2H/CJ2M adapter. Primary sources: [W465 and W342](README.md). These notes summarize only the subset needed for DM word reads.

## Transport

- FINS/UDP encapsulates one FINS frame in a UDP datagram. A typical/default destination UDP port is **9600**; verify the configured port on the actual controller.
- There is **no TCP connection** and no FINS/TCP handshake. Successful UDP `sendto()` does not prove that a PLC received or processed the command.
- A FINS network/node/unit address is not an IPv4 address. The controller's FINS/IP conversion method (automatic/static/table) determines the relationship; do not assume the final IP octet always equals the FINS node number.
- The CJ2H/CJ2M built-in Ethernet port is covered by W465. W421 describes certain separate Ethernet units, which may have different setup details.

## FINS header: first 10 bytes

| Offset | Byte | Meaning | Read request used by the field proof of concept |
| --- | --- | --- | --- |
| 0 | ICF | Information control field (command/response and response requested) | `0x80` |
| 1 | RSV | Reserved | `0x00` |
| 2 | GCT | Gateway count | `0x02` |
| 3 | DNA | Destination network | `0x00` (local network example) |
| 4 | DA1 | Destination node | Configured PLC FINS node |
| 5 | DA2 | Destination unit | `0x00` (CPU-unit example) |
| 6 | SNA | Source network | `0x00` (local network example) |
| 7 | SA1 | Source node | Configured gateway FINS node |
| 8 | SA2 | Source unit | `0x00` (example) |
| 9 | SID | Service ID, used to correlate replies | Unique among outstanding requests |

The specific ICF/GCT/DNA/SNA/unit values above describe a simple direct request; they are **not universal constants** for routed FINS networks. Verify routing fields against W465 before deploying outside the local network.

After the 10-byte header comes the FINS command code and parameters. There is no additional FINS/TCP `FINS` magic/length/handshake wrapper for UDP.

## Expected response to Memory Area Read

```text
0..9     FINS response header
10..11   command echo: 01 01
12..13   FINS end code: 00 00 for success
14..     returned DM words: 2 bytes each, network (big-endian) byte order
```

For a simple directly addressed reply, the response ICF typically identifies a response (`0xC0`), source and destination node/unit addresses reverse roles, and the SID matches the request. The implementation must validate the actual response form against W465 rather than treating any datagram with `00 00` at offsets 12..13 as valid.

## Minimum response acceptance rules

1. Reject datagrams shorter than the 14-byte response prefix.
2. Accept responses only from the configured PLC endpoint (IP and expected UDP source port, as configured); consider using a connected UDP socket.
3. Check response header fields relevant to the configured routing, reversed source/destination addresses, SID and command echo `01 01`.
4. Check the **two-byte** FINS end code before decoding values.
5. On success require **exactly** `14 + 2 * requested_words` bytes for the supported DM-word operation. Do not silently accept truncated or trailing data.
6. Do not reuse a SID while its prior response could still be in flight. With one outstanding request, vary the SID across attempts; drain/filter delayed or mismatched responses.
7. Treat timeout, malformed datagram, wrong sender/SID and nonzero end code as distinct diagnostics. A valid network response is not proof the underlying process value is fresh.

## UDP retry behavior

UDP may lose, duplicate, delay or reorder datagrams. Requests must be explicitly timed out and retried according to a bounded polling/backoff policy. The proposed `01 01` read is side-effect-free; this is **not** a reason to add generic retries for write commands. Limit outstanding reads and traffic rates; do not flood an operating PLC.

## Data quality and freshness

A successful response proves the requested register contents were returned at receipt time, **not** that the PLC program or attached measurement was updated recently. FINS DM reads in this MVP do not provide a device-origin timestamp. Record `source_timestamp = null`, attach the gateway receipt timestamp in the existing runtime, and do not infer measurement freshness or validity solely from reconnection.
