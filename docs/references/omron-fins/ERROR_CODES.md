# FINS/UDP errors and safe handling

**Sources:** W342-E1-18 end-code section **5-1-3**, command-specific sections; W465 FINS/UDP networking sections. Consult the vendor tables for the **exact** meaning of any nonzero two-byte code. Do not guess a description from a hex value.

## Response status

```text
bytes 10..11  command echo (01 01 for DM read)
bytes 12..13  two-byte FINS end code
               00 00 = successful command completion
               any other value = PLC-reported failure
```

An end code is a **16-bit response field**, not an HTTP status, socket `errno`, or C++ exception code. Keep the raw code in diagnostics, e.g. `fins_end_code_0xNNNN`, even if an additional human-readable mapping is later implemented.

## Recommended categories

| Scenario | What is actually known | Suggested behavior |
| --- | --- | --- |
| UDP send error | Local socket/send failure | Report transport error; bounded backoff |
| Response timeout | No acceptable matching response before deadline | Report timeout; allow bounded retry |
| Unexpected sender | Datagam not from configured PLC endpoint | Reject and continue waiting until deadline |
| Wrong SID/command or route | Reply does not match outstanding read | Reject; do not attribute to this request |
| Short/oversized response | Malformed or unsupported response | Reject; record malformed response |
| End code `00 00` | PLC accepted and completed the FINS read | Decode exact expected word count |
| Nonzero end code | PLC reported a command error | Preserve raw code; classify retry only after checking W342 |
| Repeated errors after recovery | Communications or command issue persists | Report source degradation; never silently mark data good |

The exact nonzero end-code mapping is intentionally **not replicated here**: it must be checked against the appropriate W342 edition and device/firmware. Do not treat every PLC-reported error as transient; invalid addresses and routing/configuration problems require operator action.

## Security and operational constraints

- Only issue `01 01` reads. Do not expose an arbitrary-command endpoint.
- Reject unintended command codes before constructing packets.
- Do not log secrets, plant IPs or raw production register dumps into public artifacts.
- FINS/UDP has no built-in transport security. Operate only on authorized and appropriately segmented OT networks.
- If a read fails, do not publish stale cached data as a new successful measurement.
