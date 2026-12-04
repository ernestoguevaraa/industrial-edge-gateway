#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

// Mitsubishi SLMP (MC Protocol QnA-compatible 3E frame) binary encoding and response
// classification for the read-only D-register subset: Device Read (command 0401, subcommand 0000,
// word units) of data registers (device code 0xA8). See docs/references/mitsubishi-slmp/ and
// docs/MVP5_SLMP_DESIGN.md.
//
// Pure functions: no I/O, no global state, no third-party library. Multi-byte fields are
// little-endian on the wire (SLMP binary code) and are assembled with shifts and masks only, so
// nothing depends on the CPU's byte order. Only Device Read of D words can be encoded: this module
// deliberately offers no way to build a write (1401) or any other command.
namespace ieg::slmp {

// ---- Frame layout (3E binary) ------------------------------------------------------------------

// Subheader (2) + network (1) + station (1) + module I/O (2) + multidrop (1) + data length (2).
// Identical layout for requests and responses; the data length counts the bytes that follow it.
inline constexpr std::size_t kHeaderSize = 9;

inline constexpr std::array<std::uint8_t, 2> kRequestSubheader{0x50, 0x00};
inline constexpr std::array<std::uint8_t, 2> kResponseSubheader{0xD0, 0x00};

// Request data after the length field: monitoring timer (2) + command (2) + subcommand (2) +
// head device number (3) + device code (1) + number of points (2).
inline constexpr std::uint16_t kReadRequestDataLength = 12;
inline constexpr std::size_t kReadRequestSize = kHeaderSize + kReadRequestDataLength; // 21

inline constexpr std::uint16_t kDeviceReadCommand = 0x0401;
inline constexpr std::uint16_t kWordUnitsSubcommand = 0x0000;
inline constexpr std::uint8_t kDeviceCodeD = 0xA8;

// Response data after the length field: end code (2), then the words (success) or the error
// information (failure): network (1) + station (1) + module I/O (2) + multidrop (1) + command (2) +
// subcommand (2).
inline constexpr std::size_t kEndCodeSize = 2;
inline constexpr std::size_t kErrorInformationSize = 9;

// Hard cap on words per Device Read in word units: 960, the SLMP upper bound for 0401/0000 word
// access. Deployments may configure a lower limit, never a higher one.
inline constexpr std::uint16_t kMaxWordsPerRead = 960;
// The head device number is a 3-byte field with subcommand 0000.
inline constexpr std::uint32_t kMaxHeadDevice = 0xFF'FFFF;
inline constexpr std::uint32_t kMaxDAreaWords = kMaxHeadDevice + 1U;
// D words addressable by default: 8000 (D0..D7999), the smallest factory default among the
// MELSEC families referenced by this project (iQ-F). The real D range is a PLC parameter, so it is
// configurable (up to kMaxDAreaWords) per client.
inline constexpr std::uint32_t kDefaultDAreaWords = 8'000;

// Monitoring timer in units of 250 ms. 0 (wait indefinitely) is never used by this project.
inline constexpr std::uint16_t kDefaultMonitoringTimer = 0x0004; // 1 s

// The largest response data length (after the length field) any D read of this subset can yield.
inline constexpr std::size_t kMaxResponseDataLength =
    kEndCodeSize + 2 * std::size_t{kMaxWordsPerRead};
inline constexpr std::size_t kMaxResponseSize = kHeaderSize + kMaxResponseDataLength;

// Destination of a request (the "request destination" fields). The defaults address the CPU of
// the station the gateway is connected to: network 0x00, station 0xFF, module I/O 0x03FF,
// multidrop 0x00.
struct SlmpRoute
{
    std::uint8_t network{0x00};
    std::uint8_t station{0xFF};
    std::uint16_t module_io{0x03FF};
    std::uint8_t multidrop{0x00};

    friend bool operator==(const SlmpRoute&, const SlmpRoute&) = default;
};

[[nodiscard]] constexpr std::uint16_t u16_from_le(std::uint8_t low, std::uint8_t high) noexcept
{
    return static_cast<std::uint16_t>((static_cast<unsigned>(high) << 8U) | low);
}

// Two's-complement reinterpretation of a raw D word (e.g. 0xFFFE -> -2). SLMP itself only
// transports raw 16-bit words; any signed meaning is a property of the PLC program.
[[nodiscard]] constexpr std::int16_t as_int16(std::uint16_t word) noexcept
{
    return static_cast<std::int16_t>(word >= 0x8000U ? static_cast<int>(word) - 0x10000
                                                     : static_cast<int>(word));
}

// ---- Request -----------------------------------------------------------------------------------

// Why a D read request is refused before anything is encoded or sent.
enum class RequestError : std::uint8_t
{
    ZeroCount,       // count == 0
    CountAboveLimit, // count > the configured (or absolute) per-read limit
    AddressOverflow, // start + count - 1 does not fit the 3-byte head device field
    OutOfDArea,      // start + count exceeds the configured D area size
};

[[nodiscard]] std::string_view to_string(RequestError error) noexcept;

struct DReadLimits
{
    std::uint16_t max_words_per_read{kMaxWordsPerRead};
    std::uint32_t d_area_words{kDefaultDAreaWords};

    friend bool operator==(const DReadLimits&, const DReadLimits&) = default;
};

// Validates a D word read [start, start + count) against `limits` (without I/O).
[[nodiscard]] std::optional<RequestError> validate_d_read(std::uint32_t start, std::uint16_t count,
                                                          const DReadLimits& limits) noexcept;

// The 21-byte 3E binary Device Read request (0401/0000) for `count` D words from D`start`.
// Precondition: the request passed validate_d_read(); only the low 24 bits of `start` are encoded.
[[nodiscard]] std::array<std::uint8_t, kReadRequestSize>
encode_d_read_request(const SlmpRoute& route, std::uint16_t monitoring_timer, std::uint32_t start,
                      std::uint16_t count) noexcept;

// ---- Response ----------------------------------------------------------------------------------

// What a received response means for the outstanding request. On TCP there is exactly one
// outstanding request per connection and 3E frames carry no serial number, so every response is
// attributed to it: there is no "foreign" category as in FINS/UDP.
enum class ResponseDisposition : std::uint8_t
{
    // Valid and successful; the words were decoded.
    Accepted,
    // Not a valid response to the outstanding request (framing or content violation). The byte
    // stream can no longer be trusted: the client closes the connection.
    Malformed,
    // Well-formed, but the PLC reported a nonzero end code. The frame was consumed completely,
    // so the connection stays usable.
    EndCodeError,
};

enum class ResponseIssue : std::uint8_t
{
    None,
    BadSubheader,       // not D0 00                                   (Malformed)
    RouteMismatch,      // network/station/module I/O/multidrop differ (Malformed)
    DataLengthTooSmall, // data length < 2: no end code                (Malformed)
    DataLengthTooLarge, // longer than any valid answer to the request (Malformed)
    Truncated,          // fewer bytes than the header announces       (Malformed)
    LengthMismatch,     // success but data length != 2 + 2 * count    (Malformed)
    NonZeroEndCode,     // end code != 0x0000                          (EndCodeError)
};

[[nodiscard]] std::string_view to_string(ResponseDisposition disposition) noexcept;
[[nodiscard]] std::string_view to_string(ResponseIssue issue) noexcept;

// Everything needed to recognise the response to one outstanding D read.
struct ExpectedDReadResponse
{
    SlmpRoute route;
    std::uint16_t word_count{};
};

// The largest response data length (after the length field) acceptable for `expected`: the
// success length 2 + 2 * count, or an end code with error information, whichever is larger.
[[nodiscard]] std::size_t max_response_data_length(const ExpectedDReadResponse& expected) noexcept;

// Result of checking the 9-byte response header. `data_length` is set whenever the header was
// long enough to contain it.
struct ResponseHeaderCheck
{
    ResponseIssue issue{ResponseIssue::None};
    std::optional<std::uint16_t> data_length;

    [[nodiscard]] bool ok() const noexcept { return issue == ResponseIssue::None; }
    friend bool operator==(const ResponseHeaderCheck&, const ResponseHeaderCheck&) = default;
};

// Checks the response header: subheader D0 00, the request's routing echoed unchanged, and a data
// length in [2, max_response_data_length(expected)]. A `header` shorter than 9 bytes is Truncated.
[[nodiscard]] ResponseHeaderCheck
check_response_header(std::span<const std::uint8_t> header,
                      const ExpectedDReadResponse& expected) noexcept;

// The error information a PLC appends to a failure response (the routing and command of the
// request that failed), decoded as is.
struct ErrorInformation
{
    SlmpRoute route;
    std::uint16_t command{};
    std::uint16_t subcommand{};

    friend bool operator==(const ErrorInformation&, const ErrorInformation&) = default;
};

struct ResponseClassification
{
    ResponseDisposition disposition{ResponseDisposition::Malformed};
    ResponseIssue issue{ResponseIssue::None};
    // Raw end code, present whenever the data was long enough to contain it (0x0000 if Accepted).
    std::optional<std::uint16_t> end_code;
    // Present for EndCodeError when exactly 9 bytes of error information follow the end code.
    std::optional<ErrorInformation> error_information;

    friend bool operator==(const ResponseClassification&, const ResponseClassification&) = default;
};

// Classifies the response data (the `data_length` bytes after the header: end code, then words
// or error information) and, only when Accepted, writes exactly expected.word_count words into
// `out` (little-endian pairs). `out` is not modified otherwise; if it holds fewer than word_count
// elements, an otherwise successful response is reported as Malformed/LengthMismatch.
[[nodiscard]] ResponseClassification
classify_d_read_response_data(std::span<const std::uint8_t> data,
                              const ExpectedDReadResponse& expected,
                              std::span<std::uint16_t> out) noexcept;

// Convenience for complete frames (tests, tools): check_response_header(), the exact frame size
// announced by the header (shorter: Truncated, longer: LengthMismatch), then
// classify_d_read_response_data().
[[nodiscard]] ResponseClassification
classify_d_read_response(std::span<const std::uint8_t> frame, const ExpectedDReadResponse& expected,
                         std::span<std::uint16_t> out) noexcept;

} // namespace ieg::slmp
