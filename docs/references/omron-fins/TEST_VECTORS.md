# FINS/UDP test vectors for read-only DM words

**Status:** independently constructed, **synthetic** fixtures for unit tests. These are not captures from Celima or a claim of interoperability with a specific PLC firmware. Validate against Omron W342/W465 and the real device separately.

## Fixture A: two DM words

Configured for a direct local network example:

- PLC: example FINS node **10** (`0x0A`)
- Gateway: example FINS node **20** (`0x14`)
- Network fields `DNA=SNA=0`, unit fields `DA2=SA2=0`
- SID `0x01`
- Read **D29001** (`0x7149`) and D29002, count 2

Request datagram (18 bytes):

```text
# ICF RSV GCT DNA DA1 DA2 SNA SA1 SA2 SID | MRC SRC AREA START  BIT COUNT
  80  00  02  00  0A  00  00  14  00  01 | 01  01  82   71 49 00 00 02
```

Representative successful response datagram (18 bytes):

```text
# ICF RSV GCT DNA DA1 DA2 SNA SA1 SA2 SID | MRC SRC END  | WORD0 WORD1
  C0  00  02  00  14  00  00  0A  00  01 | 01  01  00 00 | 12 34 AB CD
```

Expected decoded words: `[0x1234, 0xABCD]` = `[4660, 43981]` as unsigned 16-bit integers. No inference about physical values or combined 32-bit order.

## Fixture B: one DM word

Same header and SID; command body for D29005 (`0x714D`), one word:

```text
01 01 82 71 4D 00 00 01
```

If the successful response's data bytes are `FF FE`, unsigned decoding yields 65534; signed 16-bit interpretation yields -2. The network byte order is not the ordering of two adjacent PLC words.

## Negative/robustness cases

| Mutation | Expected client result |
| --- | --- |
| No response before timeout | Timeout; no fabricated measurement |
| Source IP or UDP port differs from configured peer | Ignore/reject |
| SID differs from requested SID | Ignore/reject |
| Response command echo is not `01 01` | Reject |
| Destination/source FINS node fields do not match configured route | Reject |
| Response is only 13 bytes | Reject as too short |
| End code is nonzero (synthetic `12 34`) | Report raw `0x1234` as non-success; **no invented textual meaning** |
| Success response has only one word for count 2 | Reject size mismatch |
| Success response contains unexpected trailing bytes | Reject size mismatch |
| Old response arrives after a timeout and a new SID is in use | Reject stale response; continue waiting |
| Duplicate response after completion | Must not complete a different request |
| DM address + word count exceeds configured supported range | Reject before UDP send |
| Zero word count | Reject by project policy before UDP send |

The simulator should respond only to `01 01` DM reads. Add faults deterministically (delay, drop, wrong SID, truncation, nonzero end code) to test transport and parser boundaries. Nothing here authorizes sending `01 02` or other write commands to a real PLC.

## Field-script relationship

A previously used Python read-only proof of concept also sent FINS/UDP on port 9600, used `01 01` and `0x82`, and decoded 16-bit big-endian DM words. Its node numbers came from the final octets of two IP addresses, which was a field assumption; no real endpoint addresses or observed values are reproduced here.
