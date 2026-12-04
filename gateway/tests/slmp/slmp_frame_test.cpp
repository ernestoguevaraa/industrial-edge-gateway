// SLMP 3E binary codec: request encoding, request validation, response header checks and
// response classification. Fixtures: docs/MVP5_SLMP_DESIGN.md §2 (test vectors).
#include "ieg/slmp/slmp_client.hpp"
#include "ieg/slmp/slmp_frame.hpp"
#include "slmp/slmp_test_harness.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace ieg::slmp;
using Bytes = std::vector<std::uint8_t>;

const SlmpRoute kDefaultRoute{};
const SlmpRoute kRoutedRoute{
    .network = 0x01, .station = 0x02, .module_io = 0x03E0, .multidrop = 0x05};

template <std::size_t N>
Bytes to_bytes(const std::array<std::uint8_t, N>& array)
{
    return Bytes(array.begin(), array.end());
}

// ---- Request encoding --------------------------------------------------------------------------

// Fixture A: read D100..D109 (10 words) from the connected station's CPU, monitoring timer 0x0010.
SLMP_TEST(SlmpFrame, EncodesFixtureA)
{
    const auto frame = encode_d_read_request(kDefaultRoute, 0x0010, 100, 10);
    const Bytes expected{0x50, 0x00,       // subheader
                         0x00,             // network
                         0xFF,             // station
                         0xFF, 0x03,       // module I/O 0x03FF
                         0x00,             // multidrop
                         0x0C, 0x00,       // request data length 12
                         0x10, 0x00,       // monitoring timer 0x0010 (4 s)
                         0x01, 0x04,       // command 0401 (Device Read)
                         0x00, 0x00,       // subcommand 0000 (word units)
                         0x64, 0x00, 0x00, // head device 100
                         0xA8,             // device code D
                         0x0A, 0x00};      // 10 points
    CHECK_SAME(to_bytes(frame), expected);
    CHECK_EQ(frame.size(), kReadRequestSize);
}

// Fixture B: routed request, 3-byte head device number and the 960-word maximum.
SLMP_TEST(SlmpFrame, EncodesFixtureB)
{
    const auto frame = encode_d_read_request(kRoutedRoute, 0x0004, 0x123456, 960);
    const Bytes expected{0x50, 0x00, 0x01, 0x02, 0xE0, 0x03, 0x05, 0x0C, 0x00, 0x04, 0x00,
                         0x01, 0x04, 0x00, 0x00, 0x56, 0x34, 0x12, 0xA8, 0xC0, 0x03};
    CHECK_SAME(to_bytes(frame), expected);
}

SLMP_TEST(SlmpFrame, EncodesOnlyTheLow24BitsOfTheHeadDevice)
{
    const auto frame = encode_d_read_request(kDefaultRoute, 1, 0x01FF'FFFF, 1);
    CHECK_EQ(frame[15], 0xFF);
    CHECK_EQ(frame[16], 0xFF);
    CHECK_EQ(frame[17], 0xFF);
    CHECK_EQ(frame[18], kDeviceCodeD);
}

// ---- Request validation ------------------------------------------------------------------------

SLMP_TEST(SlmpFrame, ValidatesDReads)
{
    const DReadLimits defaults{};
    CHECK(defaults.max_words_per_read == 960);
    CHECK(defaults.d_area_words == 8000);

    CHECK_SAME(validate_d_read(0, 1, defaults), std::optional<RequestError>{});
    CHECK_SAME(validate_d_read(0, 960, defaults), std::optional<RequestError>{});
    CHECK_SAME(validate_d_read(7999, 1, defaults), std::optional<RequestError>{});
    CHECK_SAME(validate_d_read(7040, 960, defaults), std::optional<RequestError>{});
    CHECK_SAME(validate_d_read(0, 0, defaults), std::optional{RequestError::ZeroCount});
    CHECK_SAME(validate_d_read(0, 961, defaults), std::optional{RequestError::CountAboveLimit});
    CHECK_SAME(validate_d_read(8000, 1, defaults), std::optional{RequestError::OutOfDArea});
    CHECK_SAME(validate_d_read(7999, 2, defaults), std::optional{RequestError::OutOfDArea});

    const DReadLimits small{.max_words_per_read = 10, .d_area_words = 100};
    CHECK_SAME(validate_d_read(0, 11, small), std::optional{RequestError::CountAboveLimit});
    CHECK_SAME(validate_d_read(90, 10, small), std::optional<RequestError>{});
    CHECK_SAME(validate_d_read(91, 10, small), std::optional{RequestError::OutOfDArea});

    // A configured limit above the hard cap does not raise the cap.
    const DReadLimits too_high{.max_words_per_read = 2000, .d_area_words = kMaxDAreaWords};
    CHECK_SAME(validate_d_read(0, 961, too_high), std::optional{RequestError::CountAboveLimit});

    // 24-bit head device field.
    const DReadLimits whole{.max_words_per_read = 960, .d_area_words = kMaxDAreaWords};
    CHECK_SAME(validate_d_read(kMaxHeadDevice, 1, whole), std::optional<RequestError>{});
    CHECK_SAME(validate_d_read(kMaxHeadDevice, 2, whole),
               std::optional{RequestError::AddressOverflow});
    CHECK_SAME(validate_d_read(0xFFFF'FFFF, 1, whole),
               std::optional{RequestError::AddressOverflow});
}

// ---- Response header ---------------------------------------------------------------------------

SLMP_TEST(SlmpFrame, AcceptsAMatchingResponseHeader)
{
    const ExpectedDReadResponse expected{.route = kDefaultRoute, .word_count = 2};
    const Bytes header{0xD0, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x06, 0x00};
    const auto check = check_response_header(header, expected);
    CHECK(check.ok());
    CHECK_SAME(check.data_length, std::optional<std::uint16_t>{6});
}

SLMP_TEST(SlmpFrame, RejectsBadResponseHeaders)
{
    const ExpectedDReadResponse expected{.route = kRoutedRoute, .word_count = 2};
    const Bytes good{0xD0, 0x00, 0x01, 0x02, 0xE0, 0x03, 0x05, 0x06, 0x00};
    CHECK(check_response_header(good, expected).ok());

    struct Case
    {
        std::size_t offset;
        std::uint8_t value;
        ResponseIssue issue;
    };
    const std::vector<Case> cases{
        {0, 0x50, ResponseIssue::BadSubheader}, // the request subheader echoed back
        {1, 0x01, ResponseIssue::BadSubheader},
        {2, 0x00, ResponseIssue::RouteMismatch}, // network
        {3, 0xFF, ResponseIssue::RouteMismatch}, // station
        {4, 0xFF, ResponseIssue::RouteMismatch}, // module I/O low
        {5, 0x00, ResponseIssue::RouteMismatch}, // module I/O high
        {6, 0x00, ResponseIssue::RouteMismatch}, // multidrop
        {7, 0x01, ResponseIssue::DataLengthTooSmall},
        {7, 0x00, ResponseIssue::DataLengthTooSmall},
        {7, 0x0C, ResponseIssue::DataLengthTooLarge}, // > max(2 + 4, 11)
    };
    for (const auto& test : cases) {
        auto header = good;
        header[test.offset] = test.value;
        const auto check = check_response_header(header, expected);
        if (check.issue != test.issue) {
            ::ieg::slmp::testing::report_failure(__FILE__, __LINE__,
                                                 "byte " + std::to_string(test.offset) + ": got " +
                                                     std::string{to_string(check.issue)} +
                                                     ", want " +
                                                     std::string{to_string(test.issue)});
        }
    }
    // The high byte of the data length counts too: 0x0106 bytes.
    auto long_header = good;
    long_header[8] = 0x01;
    CHECK_SAME(check_response_header(long_header, expected).issue,
               ResponseIssue::DataLengthTooLarge);
    CHECK_SAME(check_response_header(long_header, expected).data_length,
               std::optional<std::uint16_t>{0x0106});
    // Too short to contain a header at all.
    CHECK_SAME(check_response_header(Bytes(good.begin(), good.end() - 1), expected).issue,
               ResponseIssue::Truncated);
}

SLMP_TEST(SlmpFrame, MaximumResponseDataLengthCoversErrorInformation)
{
    CHECK_EQ(max_response_data_length({.route = {}, .word_count = 1}), 11U);
    CHECK_EQ(max_response_data_length({.route = {}, .word_count = 4}), 11U);
    CHECK_EQ(max_response_data_length({.route = {}, .word_count = 5}), 12U);
    CHECK_EQ(max_response_data_length({.route = {}, .word_count = 960}), 1922U);
    CHECK_EQ(kMaxResponseSize, 9U + 1922U);
    // An 11-byte failure response to a 1-word read is accepted by the header check.
    const Bytes header{0xD0, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x0B, 0x00};
    CHECK(check_response_header(header, {.route = {}, .word_count = 1}).ok());
}

// ---- Response data -----------------------------------------------------------------------------

SLMP_TEST(SlmpFrame, DecodesLittleEndianWords)
{
    const ExpectedDReadResponse expected{.route = kDefaultRoute, .word_count = 3};
    const Bytes data{0x00, 0x00, 0x34, 0x12, 0xFE, 0xFF, 0x00, 0x80};
    std::vector<std::uint16_t> out(3, 0);
    const auto result = classify_d_read_response_data(data, expected, out);
    CHECK_SAME(result.disposition, ResponseDisposition::Accepted);
    CHECK_SAME(result.issue, ResponseIssue::None);
    CHECK_SAME(result.end_code, std::optional<std::uint16_t>{0});
    CHECK_SAME(out, (std::vector<std::uint16_t>{0x1234, 0xFFFE, 0x8000}));
    CHECK_EQ(as_int16(out[1]), -2);
    CHECK_EQ(as_int16(out[2]), -32768);
    CHECK_EQ(as_int16(0x7FFF), 32767);
}

// Fixture A response: D100 = 0x0001, D101 = 0x1234 (2 words shown).
SLMP_TEST(SlmpFrame, ClassifiesACompleteSuccessFrame)
{
    const ExpectedDReadResponse expected{.route = kDefaultRoute, .word_count = 2};
    const Bytes frame{0xD0, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x06,
                      0x00, 0x00, 0x00, 0x01, 0x00, 0x34, 0x12};
    std::vector<std::uint16_t> out(2, 0);
    const auto result = classify_d_read_response(frame, expected, out);
    CHECK_SAME(result.disposition, ResponseDisposition::Accepted);
    CHECK_SAME(out, (std::vector<std::uint16_t>{0x0001, 0x1234}));
}

SLMP_TEST(SlmpFrame, ReportsEndCodeWithErrorInformation)
{
    const ExpectedDReadResponse expected{.route = kDefaultRoute, .word_count = 2};
    // End code 0xC051, error information: 00 FF FF 03 00 | 01 04 | 00 00.
    const Bytes frame{0xD0, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x0B, 0x00, 0x51,
                      0xC0, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x01, 0x04, 0x00, 0x00};
    std::vector<std::uint16_t> out(2, 0x5A5A);
    const auto result = classify_d_read_response(frame, expected, out);
    CHECK_SAME(result.disposition, ResponseDisposition::EndCodeError);
    CHECK_SAME(result.issue, ResponseIssue::NonZeroEndCode);
    CHECK_SAME(result.end_code, std::optional<std::uint16_t>{0xC051});
    const ErrorInformation expected_info{
        .route = kDefaultRoute, .command = 0x0401, .subcommand = 0x0000};
    CHECK_SAME(result.error_information, std::optional{expected_info});
    CHECK_SAME(out, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
}

SLMP_TEST(SlmpFrame, EndCodeWithoutStandardErrorInformationIsStillAnEndCode)
{
    const ExpectedDReadResponse expected{.route = kDefaultRoute, .word_count = 4};
    std::vector<std::uint16_t> out(4, 0x5A5A);
    for (const Bytes& data : {Bytes{0x59, 0xC0}, Bytes{0x59, 0xC0, 0x00, 0x01, 0x02}}) {
        const auto result = classify_d_read_response_data(data, expected, out);
        CHECK_SAME(result.disposition, ResponseDisposition::EndCodeError);
        CHECK_SAME(result.end_code, std::optional<std::uint16_t>{0xC059});
        CHECK(!result.error_information.has_value());
    }
    CHECK_SAME(out, (std::vector<std::uint16_t>(4, 0x5A5A)));
}

SLMP_TEST(SlmpFrame, RejectsWrongLengthsWithoutTouchingTheOutput)
{
    const ExpectedDReadResponse expected{.route = kDefaultRoute, .word_count = 2};
    std::vector<std::uint16_t> out(2, 0x5A5A);

    // Success with one word instead of two, and with a trailing byte.
    for (const Bytes& data :
         {Bytes{0x00, 0x00, 0x01, 0x00}, Bytes{0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x03}}) {
        const auto result = classify_d_read_response_data(data, expected, out);
        CHECK_SAME(result.disposition, ResponseDisposition::Malformed);
        CHECK_SAME(result.issue, ResponseIssue::LengthMismatch);
    }
    // No end code.
    CHECK_SAME(classify_d_read_response_data(Bytes{0x00}, expected, out).issue,
               ResponseIssue::DataLengthTooSmall);
    // Output buffer too small for an otherwise valid response.
    std::vector<std::uint16_t> one(1, 0x5A5A);
    CHECK_SAME(
        classify_d_read_response_data(Bytes{0x00, 0x00, 0x01, 0x00, 0x02, 0x00}, expected, one)
            .issue,
        ResponseIssue::LengthMismatch);
    CHECK_SAME(one, (std::vector<std::uint16_t>{0x5A5A}));

    // Complete frames shorter or longer than the header announces.
    const Bytes frame{0xD0, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x06,
                      0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00};
    CHECK_SAME(classify_d_read_response(Bytes(frame.begin(), frame.end() - 1), expected, out).issue,
               ResponseIssue::Truncated);
    auto longer = frame;
    longer.push_back(0x00);
    CHECK_SAME(classify_d_read_response(longer, expected, out).issue,
               ResponseIssue::LengthMismatch);
    CHECK_SAME(out, (std::vector<std::uint16_t>{0x5A5A, 0x5A5A}));
}

// ---- Stable names ------------------------------------------------------------------------------

SLMP_TEST(SlmpFrame, NamesAreStable)
{
    CHECK_SAME(to_string(RequestError::ZeroCount), std::string_view{"zero_count"});
    CHECK_SAME(to_string(RequestError::CountAboveLimit), std::string_view{"count_above_limit"});
    CHECK_SAME(to_string(RequestError::AddressOverflow), std::string_view{"address_overflow"});
    CHECK_SAME(to_string(RequestError::OutOfDArea), std::string_view{"out_of_d_area"});
    CHECK_SAME(to_string(ResponseDisposition::Accepted), std::string_view{"accepted"});
    CHECK_SAME(to_string(ResponseDisposition::Malformed), std::string_view{"malformed"});
    CHECK_SAME(to_string(ResponseDisposition::EndCodeError), std::string_view{"end_code_error"});
    CHECK_SAME(to_string(ResponseIssue::BadSubheader), std::string_view{"bad_subheader"});
    CHECK_SAME(to_string(ResponseIssue::RouteMismatch), std::string_view{"route_mismatch"});
    CHECK_SAME(to_string(ResponseIssue::DataLengthTooSmall),
               std::string_view{"data_length_too_small"});
    CHECK_SAME(to_string(ResponseIssue::DataLengthTooLarge),
               std::string_view{"data_length_too_large"});
    CHECK_SAME(to_string(ResponseIssue::Truncated), std::string_view{"truncated"});
    CHECK_SAME(to_string(ResponseIssue::LengthMismatch), std::string_view{"length_mismatch"});
    CHECK_SAME(to_string(ResponseIssue::NonZeroEndCode), std::string_view{"nonzero_end_code"});

    CHECK_SAME(to_string(SlmpErrorKind::InvalidRequest), std::string_view{"invalid_request"});
    CHECK_SAME(to_string(SlmpErrorKind::NotOpen), std::string_view{"not_open"});
    CHECK_SAME(to_string(SlmpErrorKind::ConnectFailed), std::string_view{"connect_failed"});
    CHECK_SAME(to_string(SlmpErrorKind::SendFailed), std::string_view{"send_failed"});
    CHECK_SAME(to_string(SlmpErrorKind::ReceiveFailed), std::string_view{"receive_failed"});
    CHECK_SAME(to_string(SlmpErrorKind::ConnectionClosed), std::string_view{"connection_closed"});
    CHECK_SAME(to_string(SlmpErrorKind::Timeout), std::string_view{"timeout"});
    CHECK_SAME(to_string(SlmpErrorKind::MalformedResponse), std::string_view{"malformed_response"});
    CHECK_SAME(to_string(SlmpErrorKind::EndCode), std::string_view{"slmp_end_code"});

    CHECK_SAME(diagnostic(SlmpError{.kind = SlmpErrorKind::EndCode,
                                    .end_code = 0xC051,
                                    .system_errno = std::nullopt,
                                    .detail = {}}),
               std::string{"slmp_end_code_0xC051"});
    CHECK_SAME(diagnostic(SlmpError{.kind = SlmpErrorKind::Timeout,
                                    .end_code = std::nullopt,
                                    .system_errno = std::nullopt,
                                    .detail = {}}),
               std::string{"timeout"});
}

SLMP_TEST(SlmpFrame, ResultAccessorsEnforceTheirPreconditions)
{
    const auto ok = DReadResult::success(DReadInfo{.start = 1, .count = 2});
    const auto failed = DReadResult::failure(SlmpError{});
    CHECK(ok.ok());
    CHECK(!failed.ok());
    bool threw = false;
    try {
        static_cast<void>(ok.error());
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        static_cast<void>(failed.value());
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
}

} // namespace

SLMP_TEST_MAIN()
