# Read-only DM Memory Area Read (01 01)

**Normative source:** Omron W342-E1-18, section **5-3-2**, [reference index](README.md). The operation reads consecutive memory words. This project deliberately excludes Memory Area Write (`01 02`).

## Command body (after the 10-byte FINS header)

| Offset within command body | Bytes | Description |
| --- | --- | --- |
| 0–1 | `01 01` | MRC/SRC: Memory Area Read |
| 2 | `82` | DM **word** area code |
| 3–4 | `AA BB` | Start DM word number as unsigned 16-bit big-endian |
| 5 | `00` | Bit position (zero for word reads) |
| 6–7 | `NN NN` | Number of consecutive words, unsigned 16-bit big-endian |

Example: D29001 decimal = `0x7149`; read two words (`0x0002`):

```text
01 01 82 71 49 00 00 02
```

The example is a **command-body example**, not a complete UDP payload; prepend the FINS header. D29001 is an addressing demonstration, **not** evidence that a production PLC stores a particular plant measurement there.

## Response

- Response command code `01 01` and two-byte FINS end code follow the 10-byte header.
- `00 00` indicates successful completion; nonzero means the read did not succeed, regardless of payload bytes.
- On success, a word-area read of `N` elements returns `2*N` bytes after byte 13.
- Each DM word consists of two bytes in big-endian order (e.g. `12 34` represents unsigned `0x1234 = 4660`).

## Interpretation is not part of FINS

A single DM register is a raw 16-bit word. Signed `int16` requires explicit two's-complement interpretation. Wider values (such as `uint32`, `int32` or floats) require **a confirmed PLC register map and word order**; do not infer upper/lower-word ordering from the network byte order. Scaling, units and meaning require the Ladder/HMI/PLC project or an independently validated mapping.

## Validation and safety

- Check configured DM start address/range against the exact CPU memory capacity; FINS field width alone does not guarantee a word exists on every PLC model.
- Require `count > 0` for this adapter even though the vendor defines a zero-count behavior.
- Bound count by documented device response-size limits and configured maximum UDP payload; never use a huge count merely because it fits into 16 bits.
- Reject integer overflow in `start + count - 1`.
- Avoid reading unknown ranges repeatedly in production. Start with an approved small block and a conservative polling interval.
- Publish `DataQuality::Good` only for a successfully decoded *protocol* read under the current gateway semantics; it does not certify physical sensor freshness.
