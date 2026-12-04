#include "ieg/slmp/slmp_frame.hpp"

#include <algorithm>

namespace ieg::slmp {
namespace {

constexpr std::uint8_t low_byte(std::uint32_t value) noexcept
{
    return static_cast<std::uint8_t>(value & 0xFFU);
}

constexpr std::uint8_t byte_at(std::uint32_t value, unsigned index) noexcept
{
    return static_cast<std::uint8_t>((value >> (8U * index)) & 0xFFU);
}

// Header offsets (identical for requests and responses).
constexpr std::size_t kSubheader0 = 0;
constexpr std::size_t kSubheader1 = 1;
// Network (2), station (3), module I/O (4, 5: little-endian), multidrop (6).
constexpr std::size_t kRoute = 2;
constexpr std::size_t kDataLengthLow = 7;
constexpr std::size_t kDataLengthHigh = 8;

SlmpRoute route_at(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept
{
    return SlmpRoute{.network = bytes[offset],
                     .station = bytes[offset + 1],
                     .module_io = u16_from_le(bytes[offset + 2], bytes[offset + 3]),
                     .multidrop = bytes[offset + 4]};
}

ResponseClassification classify(ResponseDisposition disposition, ResponseIssue issue,
                                std::optional<std::uint16_t> end_code = std::nullopt,
                                std::optional<ErrorInformation> info = std::nullopt) noexcept
{
    return ResponseClassification{.disposition = disposition,
                                  .issue = issue,
                                  .end_code = end_code,
                                  .error_information = info};
}

} // namespace

std::string_view to_string(RequestError error) noexcept
{
    switch (error) {
    case RequestError::ZeroCount:
        return "zero_count";
    case RequestError::CountAboveLimit:
        return "count_above_limit";
    case RequestError::AddressOverflow:
        return "address_overflow";
    case RequestError::OutOfDArea:
        return "out_of_d_area";
    }
    return "unknown";
}

std::optional<RequestError> validate_d_read(std::uint32_t start, std::uint16_t count,
                                            const DReadLimits& limits) noexcept
{
    if (count == 0) {
        return RequestError::ZeroCount;
    }
    const auto limit = std::min(limits.max_words_per_read, kMaxWordsPerRead);
    if (count > limit) {
        return RequestError::CountAboveLimit;
    }
    // Computed in 64 bits: start + count cannot overflow there.
    const std::uint64_t end = std::uint64_t{start} + std::uint64_t{count}; // one past the last
    if (end - 1U > kMaxHeadDevice) {
        return RequestError::AddressOverflow;
    }
    if (end > limits.d_area_words) {
        return RequestError::OutOfDArea;
    }
    return std::nullopt;
}

std::array<std::uint8_t, kReadRequestSize> encode_d_read_request(const SlmpRoute& route,
                                                                 std::uint16_t monitoring_timer,
                                                                 std::uint32_t start,
                                                                 std::uint16_t count) noexcept
{
    return {kRequestSubheader[0],
            kRequestSubheader[1],
            route.network,
            route.station,
            low_byte(route.module_io),
            byte_at(route.module_io, 1),
            route.multidrop,
            low_byte(kReadRequestDataLength),
            byte_at(kReadRequestDataLength, 1),
            low_byte(monitoring_timer),
            byte_at(monitoring_timer, 1),
            low_byte(kDeviceReadCommand),
            byte_at(kDeviceReadCommand, 1),
            low_byte(kWordUnitsSubcommand),
            byte_at(kWordUnitsSubcommand, 1),
            byte_at(start, 0),
            byte_at(start, 1),
            byte_at(start, 2),
            kDeviceCodeD,
            low_byte(count),
            byte_at(count, 1)};
}

std::string_view to_string(ResponseDisposition disposition) noexcept
{
    switch (disposition) {
    case ResponseDisposition::Accepted:
        return "accepted";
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
    case ResponseIssue::BadSubheader:
        return "bad_subheader";
    case ResponseIssue::RouteMismatch:
        return "route_mismatch";
    case ResponseIssue::DataLengthTooSmall:
        return "data_length_too_small";
    case ResponseIssue::DataLengthTooLarge:
        return "data_length_too_large";
    case ResponseIssue::Truncated:
        return "truncated";
    case ResponseIssue::LengthMismatch:
        return "length_mismatch";
    case ResponseIssue::NonZeroEndCode:
        return "nonzero_end_code";
    }
    return "unknown";
}

std::size_t max_response_data_length(const ExpectedDReadResponse& expected) noexcept
{
    return std::max(kEndCodeSize + 2 * std::size_t{expected.word_count},
                    kEndCodeSize + kErrorInformationSize);
}

ResponseHeaderCheck check_response_header(std::span<const std::uint8_t> header,
                                          const ExpectedDReadResponse& expected) noexcept
{
    using enum ResponseIssue;
    if (header.size() < kHeaderSize) {
        return {.issue = Truncated, .data_length = std::nullopt};
    }
    const auto length = u16_from_le(header[kDataLengthLow], header[kDataLengthHigh]);
    const auto fail = [length](ResponseIssue issue) {
        return ResponseHeaderCheck{.issue = issue, .data_length = length};
    };
    if (header[kSubheader0] != kResponseSubheader[0] ||
        header[kSubheader1] != kResponseSubheader[1]) {
        return fail(BadSubheader);
    }
    if (route_at(header, kRoute) != expected.route) {
        return fail(RouteMismatch);
    }
    if (length < kEndCodeSize) {
        return fail(DataLengthTooSmall);
    }
    if (length > max_response_data_length(expected)) {
        return fail(DataLengthTooLarge);
    }
    return fail(None);
}

ResponseClassification classify_d_read_response_data(std::span<const std::uint8_t> data,
                                                     const ExpectedDReadResponse& expected,
                                                     std::span<std::uint16_t> out) noexcept
{
    using enum ResponseDisposition;
    using enum ResponseIssue;

    if (data.size() < kEndCodeSize) {
        return classify(Malformed, DataLengthTooSmall);
    }
    const auto end_code = u16_from_le(data[0], data[1]);
    if (end_code != 0x0000) {
        // The content after a failure end code is informational only.
        std::optional<ErrorInformation> info;
        if (data.size() == kEndCodeSize + kErrorInformationSize) {
            // End code (0, 1), route (2..6), command (7, 8), subcommand (9, 10).
            info = ErrorInformation{.route = route_at(data, 2),
                                    .command = u16_from_le(data[7], data[8]),
                                    .subcommand = u16_from_le(data[9], data[10])};
        }
        return classify(EndCodeError, NonZeroEndCode, end_code, info);
    }
    const std::size_t words = expected.word_count;
    if (data.size() != kEndCodeSize + 2 * words || out.size() < words) {
        return classify(Malformed, LengthMismatch, end_code);
    }
    for (std::size_t i = 0; i < words; ++i) {
        const std::size_t offset = kEndCodeSize + 2 * i;
        out[i] = u16_from_le(data[offset], data[offset + 1]);
    }
    return classify(Accepted, None, end_code);
}

ResponseClassification classify_d_read_response(std::span<const std::uint8_t> frame,
                                                const ExpectedDReadResponse& expected,
                                                std::span<std::uint16_t> out) noexcept
{
    using enum ResponseDisposition;
    const auto header = check_response_header(frame, expected);
    const auto data_length = header.data_length;
    if (!header.ok() || !data_length) {
        return classify(Malformed, header.issue);
    }
    const std::size_t total = kHeaderSize + *data_length;
    if (frame.size() < total) {
        return classify(Malformed, ResponseIssue::Truncated);
    }
    if (frame.size() > total) {
        return classify(Malformed, ResponseIssue::LengthMismatch);
    }
    return classify_d_read_response_data(frame.subspan(kHeaderSize), expected, out);
}

} // namespace ieg::slmp
