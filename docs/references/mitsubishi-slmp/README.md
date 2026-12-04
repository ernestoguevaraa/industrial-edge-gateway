# Mitsubishi Electric SLMP / MC Protocol — engineering reference

**Status:** protocol reference. MVP 5 implements read-only acquisition of D-register words
over SLMP 3E binary/TCP (Device Read 0401/0000): client, decoders, acquisition source, `slmp:`
configuration, runtime integration and a PLC simulator for tests. It has **not** been tested
against a real PLC. See [MVP5_SLMP_DESIGN.md](../../MVP5_SLMP_DESIGN.md)
for the implemented subset, test vectors and open points. These notes are not a vendor
certification, a substitute for the current manufacturer manuals, or a PLC compatibility
guarantee.

## Official sources

1. **Mitsubishi Electric, SLMP Reference Manual, SH-080956ENG**.
   Official PDF: https://www.mitsubishielectric.com/dl/fa/document/manual/plc/sh080956eng/sh080956engl.pdf
   - Chapter 3: communication procedures for TCP/IP and UDP/IP.
   - Chapter 4: request/response messages, 3E/4E frames, destination addressing,
     length fields, monitoring timer, end codes and encoding.
   - Chapter 5.2: device access, device codes and **Read (command 0401)**.
   - Consult the manual revision and compatible PLC/module manual before deployment.
2. **Mitsubishi Electric, MELSEC iQ-F Ethernet Communication Function User's Manual,
   JY997D56001**.
   Official PDF: https://www.mitsubishielectric.com/dl/fa/document/manual/plcf/jy997d56001/jy997d56001k.pdf
   - SLMP / MC Protocol compatibility and supported frames/commands are device-specific.
   - Appendix 2 compares MC Protocol and SLMP; confirm the applicable FX5 model and firmware.
3. **Mitsubishi Electric, Network-related product manual catalogue**.
   https://www.mitsubishielectric.co.jp/fa/download/search.page?kisyu=%2Fplcnet&lang=2&mode=manual
   - Use to locate current manuals and revisions, including SH-080956ENG.

The linked manufacturer PDFs are *not* redistributed in this repository.

## Protocol overview (facts from the SLMP manual)

- SLMP is a manufacturer-defined Ethernet communications protocol for compatible
  devices. It supports TCP/IP and UDP/IP; transport and open settings depend on the module.
- SLMP **3E** binary framing is compatible in format with QnA-compatible **3E MC Protocol**
  frames. 4E is a distinct format with serial-number support; do not conflate them.
- Binary 3E request subheader: `50 00`; binary 3E response subheader: `D0 00`.
  The complete application frame includes destination network/station/module information,
  request-data length, monitoring timer and command data; responses include an end code.
- Multi-byte binary protocol fields are generally encoded **least-significant byte first**.
  Verify the specific field format in chapter 4; do not assume network byte order.
- **Read command 0401** in binary appears on the wire as bytes `01 04`.
  For ordinary word-device batch reads the subcommand is `0000` (bytes `00 00`).
  A binary request specifies the head device number, device code and point count.
- A **zero end code** denotes success. Nonzero end codes are errors requiring interpretation
  using the applicable PLC/module manual; do not publish those payloads as good telemetry.
- Device area code, addressing radix, allowed head-device values and maximum points depend
  on the selected device and PLC family. Do not assume all D registers or devices are
  accessible on all models. The SLMP manual's command-specific limits are upper bounds,
  not guarantees for every connected module.

## Project engineering considerations (not vendor requirements)

- For future work, an intentionally narrow acquisition capability could use
  read-only **3E Binary over TCP** with device D word reads via 0401.
  This is a *potential scope*, not a recorded implementation or task instruction.
- Keep SLMP framing and response validation separate from gateway acquisition/polling
  and from protocol-neutral telemetry values.
- Treat TCP as a byte stream: handle partial reads, length validation, timeouts,
  connection loss and unexpected responses. Do not parse each `recv()` as one frame.
- Make endpoint, station routing and polling limits explicit in configuration.
  Keep device access read-only unless a separately reviewed requirement changes it.
- A generic PLC simulator or synthetic reply does not establish hardware compatibility.

## Facts still requiring device-specific confirmation

| Area | Verification |
| --- | --- |
| Hardware | PLC model, CPU, Ethernet module, firmware, supported MC/SLMP frames |
| Network | TCP/UDP selection, configured service port and open settings |
| Routing | Network number, station number, module I/O number, multidrop number |
| Memory | Supported D device code/range, addressing and maximum safe batch size |
| Data semantics | Word order of multiword values, scaling, timestamp and quality policy |
| Faults | Device-specific end-code meaning, reconnect limits, permitted polling rate |

**Evidence levels:** frame and command facts above come from the official SLMP manual;
potential adapter architecture and verification recommendations are project engineering
judgments. No real Mitsubishi PLC has been tested.
