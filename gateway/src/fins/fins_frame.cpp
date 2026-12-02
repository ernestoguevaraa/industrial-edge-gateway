#include "ieg/fins/fins_frame.hpp"

#include <algorithm>

namespace ieg::fins {
namespace {

constexpr std::uint8_t high_byte(std::uint16_t value) noexcept
{
    return static_cast<std::uint8_t>(value >> 8U);
}

constexpr std::uint8_t low_byte(std::uint16_t value) noexcept
{
    return static_cast<std::uint8_t>(value & 0xFFU);
}

// Header offsets (FINS_UDP_PROTOCOL.md, "FINS header: first 10 bytes").
constexpr std::size_t kIcf = 0;
constexpr std::size_t kDna = 3;
constexpr std::size_t kDa1 = 4;
constexpr std::size_t kDa2 = 5;
constexpr std::size_t kSna = 6;
constexpr std::size_t kSa1 = 7;
constexpr std::size_t kSa2 = 8;
constexpr std::size_t kSid = 9;
// Response body offsets.
constexpr std::size_t kMrc = 10;
constexpr std::size_t kSrc = 11;
constexpr std::size_t kEndCodeHigh = 12;
constexpr std::size_t kEndCodeLow = 13;

ResponseClassification classify(ResponseDisposition disposition, ResponseIssue issue,
                                std::optional<std::uint16_t> end_code = std::nullopt) noexcept
{
    return ResponseClassification{.disposition = disposition, .issue = issue, .end_code = end_code};
}

} // namespace

std::array<std::uint8_t, kHeaderSize> encode_header(const FinsHeader& header) noexcept
{
    return {header.icf,
            header.rsv,
            header.gct,
            header.destination.network,
            header.destination.node,
            header.destination.unit,
            header.source.network,
            header.source.node,
            header.source.unit,
            header.sid};
}

FinsHeader make_request_header(const FinsRoute& route, std::uint8_t sid) noexcept
{
    return FinsHeader{.icf = kIcfCommandResponseRequired,
                      .rsv = 0x00,
                      .gct = route.gateway_count,
                      .destination = route.plc,
                      .source = route.gateway,
                      .sid = sid};
}

std::string_view to_string(RequestError error) noexcept
{
    switch (error) {
    case RequestError::ZeroCount:
        return "zero_count";
    case RequestError::CountAboveLimit:
        return "count_above_limit";
    case RequestError::AddressOverflow:
        return "address_overflow";
    case RequestError::OutOfDmArea:
        return "out_of_dm_area";
    }
    return "unknown";
}

std::optional<RequestError> validate_dm_read(std::uint16_t start, std::uint16_t count,
                                             const DmReadLimits& limits) noexcept
{
    if (count == 0) {
        return RequestError::ZeroCount;
    }
    const auto limit = limits.max_words_per_read < kMaxDmWordsPerRead ? limits.max_words_per_read
                                                                      : kMaxDmWordsPerRead;
    if (count > limit) {
        return RequestError::CountAboveLimit;
    }
    // Computed in 32 bits: start + count - 1 cannot overflow there.
    const std::uint32_t end = std::uint32_t{start} + std::uint32_t{count}; // one past the last
    if (end - 1U > 0xFFFFU) {
        return RequestError::AddressOverflow;
    }
    if (end > limits.dm_area_words) {
        return RequestError::OutOfDmArea;
    }
    return std::nullopt;
}

std::array<std::uint8_t, kDmReadRequestSize>
encode_dm_read_request(const FinsHeader& header, std::uint16_t start, std::uint16_t count) noexcept
{
    const auto head = encode_header(header);
    std::array<std::uint8_t, kDmReadRequestSize> frame{};
    std::copy(head.begin(), head.end(), frame.begin());
    frame[10] = kMemoryAreaReadMrc;
    frame[11] = kMemoryAreaReadSrc;
    frame[12] = kDmWordArea;
    frame[13] = high_byte(start);
    frame[14] = low_byte(start);
    frame[15] = 0x00; // bit position: always 0 for word reads
    frame[16] = high_byte(count);
    frame[17] = low_byte(count);
    return frame;
}

std::string_view to_string(ResponseDisposition disposition) noexcept
{
    switch (disposition) {
    case ResponseDisposition::Accepted:
        return "accepted";
    case ResponseDisposition::Foreign:
        return "foreign";
    case ResponseDisposition::Malformed:
        return "malformed";
    case ResponseDisposition::EndCodeError:
        return "end_code_error";
    }
    return "unknown";
}

std::string_view to_string(ResponseIssue issue) noexcept
{
    switch (issue) {
    case ResponseIssue::None:
        return "none";
    case ResponseIssue::TooShortForHeader:
        return "too_short_for_header";
    case ResponseIssue::NotAResponse:
        return "not_a_response";
    case ResponseIssue::RouteMismatch:
        return "route_mismatch";
    case ResponseIssue::SidMismatch:
        return "sid_mismatch";
    case ResponseIssue::CommandMismatch:
        return "command_mismatch";
    case ResponseIssue::Truncated:
        return "truncated";
    case ResponseIssue::LengthMismatch:
        return "length_mismatch";
    case ResponseIssue::NonZeroEndCode:
        return "nonzero_end_code";
    }
    return "unknown";
}

ResponseClassification classify_dm_read_response(std::span<const std::uint8_t> datagram,
                                                 const ExpectedDmResponse& expected,
                                                 std::span<std::uint16_t> out) noexcept
{
    using enum ResponseDisposition;
    using enum ResponseIssue;

    if (datagram.size() < kHeaderSize) {
        return classify(Foreign, TooShortForHeader);
    }
    if ((datagram[kIcf] & kIcfResponseBit) == 0) {
        return classify(Foreign, NotAResponse);
    }
    // A response travels back: its destination is our gateway, its source the PLC.
    const FinsAddress destination{
        .network = datagram[kDna], .node = datagram[kDa1], .unit = datagram[kDa2]};
    const FinsAddress source{
        .network = datagram[kSna], .node = datagram[kSa1], .unit = datagram[kSa2]};
    if (destination != expected.route.gateway || source != expected.route.plc) {
        return classify(Foreign, RouteMismatch);
    }
    if (datagram[kSid] != expected.sid) {
        return classify(Foreign, SidMismatch);
    }
    // From here the datagram claims to answer the outstanding request.
    if (datagram.size() < kSrc + 1) {
        return classify(Malformed, Truncated);
    }
    if (datagram[kMrc] != kMemoryAreaReadMrc || datagram[kSrc] != kMemoryAreaReadSrc) {
        return classify(Foreign, CommandMismatch);
    }
    if (datagram.size() < kResponsePrefixSize) {
        return classify(Malformed, Truncated);
    }
    const auto end_code = word_from_bytes(datagram[kEndCodeHigh], datagram[kEndCodeLow]);
    if (end_code != 0x0000) {
        // Any payload after a failure end code is irrelevant and ignored.
        return classify(EndCodeError, NonZeroEndCode, end_code);
    }
    const std::size_t words = expected.word_count;
    if (datagram.size() != kResponsePrefixSize + 2 * words || out.size() < words) {
        return classify(Malformed, LengthMismatch, end_code);
    }
    for (std::size_t i = 0; i < words; ++i) {
        const std::size_t offset = kResponsePrefixSize + 2 * i;
        out[i] = word_from_bytes(datagram[offset], datagram[offset + 1]);
    }
    return classify(Accepted, None, end_code);
}

} // namespace ieg::fins
