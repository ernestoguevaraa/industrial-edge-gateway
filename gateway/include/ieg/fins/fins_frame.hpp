#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

// Omron FINS frame encoding and response classification for the read-only DM word subset
// (Memory Area Read 01 01, DM word area 0x82). See docs/references/omron-fins/ and
// docs/MVP4_FINS_DESIGN.md.
//
// Pure functions: no I/O, no global state, no third-party library. Multi-byte fields are
// big-endian on the wire and are assembled with shifts and masks only, so nothing depends on the
// CPU's byte order. Only Memory Area Read can be encoded: this module deliberately offers no way
// to build a write (01 02) or any other command.
namespace ieg::fins {

// Typical/default FINS/UDP port; the controller's configured port governs (W465).
inline constexpr std::uint16_t kDefaultUdpPort = 9600;

inline constexpr std::size_t kHeaderSize = 10;
// Header + command echo (2) + end code (2).
inline constexpr std::size_t kResponsePrefixSize = 14;
// Header + MRC/SRC (2) + area (1) + start word (2) + bit (1) + count (2).
inline constexpr std::size_t kDmReadRequestSize = 18;

inline constexpr std::uint8_t kMemoryAreaReadMrc = 0x01;
inline constexpr std::uint8_t kMemoryAreaReadSrc = 0x01;
inline constexpr std::uint8_t kDmWordArea = 0x82;

// ICF bits used by this subset. 0x80 = "use gateway" + command + response required.
inline constexpr std::uint8_t kIcfCommandResponseRequired = 0x80;
inline constexpr std::uint8_t kIcfResponseBit = 0x40;

// Upper bound of the gateway count (GCT) accepted by this implementation; 0x02 is the usual value.
inline constexpr std::uint8_t kMaxGatewayCount = 0x07;
// FINS network addresses: 0 = local network, 1..127 = remote networks.
inline constexpr std::uint8_t kMaxNetwork = 127;

// Hard cap on words per Memory Area Read: 999, the CJ2 default decided for this project
// (docs/MVP4_FINS_DESIGN.md §8). Deployments may configure a lower limit, never a higher one.
inline constexpr std::uint16_t kMaxDmWordsPerRead = 999;
// DM words addressable by default: 32,768 (D00000..D32767), the CJ2 default decided for this
// project. Configurable (lower) per client because the real capacity depends on the CPU model.
inline constexpr std::uint32_t kDefaultDmAreaWords = 32'768;

// One FINS node address. Not an IP address; the PLC's FINS/IP conversion decides the mapping.
struct FinsAddress
{
    std::uint8_t network{0}; // DNA / SNA
    std::uint8_t node{0};    // DA1 / SA1
    std::uint8_t unit{0};    // DA2 / SA2 (0x00 = CPU unit)

    friend bool operator==(const FinsAddress&, const FinsAddress&) = default;
};

// The fixed 10-byte FINS header.
struct FinsHeader
{
    std::uint8_t icf{kIcfCommandResponseRequired};
    std::uint8_t rsv{0x00};
    std::uint8_t gct{0x02};
    FinsAddress destination; // DNA, DA1, DA2
    FinsAddress source;      // SNA, SA1, SA2
    std::uint8_t sid{0x00};

    friend bool operator==(const FinsHeader&, const FinsHeader&) = default;
};

// The static routing of one PLC <-> gateway pair: where requests go and who sends them.
struct FinsRoute
{
    FinsAddress plc;     // destination of requests (DNA/DA1/DA2)
    FinsAddress gateway; // source of requests (SNA/SA1/SA2)
    std::uint8_t gateway_count{0x02};

    friend bool operator==(const FinsRoute&, const FinsRoute&) = default;
};

[[nodiscard]] constexpr std::uint16_t word_from_bytes(std::uint8_t high, std::uint8_t low) noexcept
{
    return static_cast<std::uint16_t>((static_cast<unsigned>(high) << 8U) | low);
}

// Two's-complement reinterpretation of a raw DM word (e.g. 0xFFFE -> -2). FINS itself only
// transports raw 16-bit words; any signed meaning is a property of the PLC program.
[[nodiscard]] constexpr std::int16_t as_int16(std::uint16_t word) noexcept
{
    return static_cast<std::int16_t>(word >= 0x8000U ? static_cast<int>(word) - 0x10000
                                                     : static_cast<int>(word));
}

// ---- Encoding ----------------------------------------------------------------------------------

[[nodiscard]] std::array<std::uint8_t, kHeaderSize>
encode_header(const FinsHeader& header) noexcept;

// The request header of `route` with service ID `sid`.
[[nodiscard]] FinsHeader make_request_header(const FinsRoute& route, std::uint8_t sid) noexcept;

// Why a DM read request is refused before anything is encoded or sent.
enum class RequestError : std::uint8_t
{
    ZeroCount,       // count == 0 (project policy, although FINS defines a zero-count behavior)
    CountAboveLimit, // count > the configured (or absolute) per-read limit
    AddressOverflow, // start + count - 1 does not fit the 16-bit word address
    OutOfDmArea,     // start + count exceeds the configured DM area size
};

[[nodiscard]] std::string_view to_string(RequestError error) noexcept;

struct DmReadLimits
{
    std::uint16_t max_words_per_read{kMaxDmWordsPerRead};
    std::uint32_t dm_area_words{kDefaultDmAreaWords};
};

// Validates a DM word read [start, start + count) against `limits` (without I/O).
[[nodiscard]] std::optional<RequestError> validate_dm_read(std::uint16_t start, std::uint16_t count,
                                                           const DmReadLimits& limits) noexcept;

// The 18-byte Memory Area Read datagram for DM words. Precondition: the request passed
// validate_dm_read() (encoding itself accepts any 16-bit values; it never sends anything).
[[nodiscard]] std::array<std::uint8_t, kDmReadRequestSize>
encode_dm_read_request(const FinsHeader& header, std::uint16_t start, std::uint16_t count) noexcept;

// ---- Response classification -------------------------------------------------------------------

// What the client must do with a received datagram.
enum class ResponseDisposition : std::uint8_t
{
    // A valid, successful response to the outstanding request; the words were decoded.
    Accepted,
    // Not attributable to the outstanding request (wrong route, SID, command, not a response,
    // too short to read the header). Discard it and keep waiting until the deadline.
    Foreign,
    // Attributable to the outstanding request (route and SID match) but unusable: truncated,
    // trailing bytes or a wrong word count. Completes the request as a failure.
    Malformed,
    // Attributable, well-formed, but the PLC reported a nonzero FINS end code.
    EndCodeError,
};

// The specific reason behind a disposition (Accepted has None).
enum class ResponseIssue : std::uint8_t
{
    None,
    TooShortForHeader, // < 10 bytes: nothing can be attributed       (Foreign)
    NotAResponse,      // ICF response bit (0x40) is clear            (Foreign)
    RouteMismatch,     // addresses are not the reversed request route (Foreign)
    SidMismatch,       // SID differs from the outstanding request    (Foreign)
    CommandMismatch,   // command echo is not 01 01                   (Foreign)
    Truncated,         // < 14 bytes after a matching header          (Malformed)
    LengthMismatch,    // success but not exactly 14 + 2 * count bytes (Malformed)
    NonZeroEndCode,    // end code != 0x0000                          (EndCodeError)
};

[[nodiscard]] std::string_view to_string(ResponseDisposition disposition) noexcept;
[[nodiscard]] std::string_view to_string(ResponseIssue issue) noexcept;

// Everything needed to recognise the response to one outstanding DM read.
struct ExpectedDmResponse
{
    FinsRoute route;
    std::uint8_t sid{};
    std::uint16_t word_count{};
};

struct ResponseClassification
{
    ResponseDisposition disposition{ResponseDisposition::Foreign};
    ResponseIssue issue{ResponseIssue::None};
    // The raw two-byte end code, present whenever the datagram was long enough and attributable
    // (also for Accepted, where it is 0x0000).
    std::optional<std::uint16_t> end_code;

    friend bool operator==(const ResponseClassification&, const ResponseClassification&) = default;
};

// Classifies `datagram` as the response to `expected` and, only when Accepted, writes exactly
// expected.word_count words into `out` (big-endian pairs). `out` is not modified unless the
// result is Accepted; if it holds fewer than word_count elements, an otherwise successful
// response is reported as Malformed/LengthMismatch instead of overrunning it.
//
// Check order: header length, ICF response bit, reversed route (response DNA/DA1/DA2 equal the
// request's source, SNA/SA1/SA2 equal the request's destination), SID, command echo (01 01),
// end code, exact length. RSV and GCT are not checked (devices decrement or vary GCT).
[[nodiscard]] ResponseClassification
classify_dm_read_response(std::span<const std::uint8_t> datagram,
                          const ExpectedDmResponse& expected,
                          std::span<std::uint16_t> out) noexcept;

} // namespace ieg::fins
