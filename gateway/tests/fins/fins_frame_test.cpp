// Encoding/decoding tests of the pure FINS frame module against the synthetic fixtures of
// docs/references/omron-fins/TEST_VECTORS.md.

#include "fins/fins_test_harness.hpp"
#include "ieg/fins/fins_client.hpp"
#include "ieg/fins/fins_frame.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace {

using namespace ieg::fins;

using Bytes = std::vector<std::uint8_t>;

// Fixture A/B route: PLC node 10, gateway node 20, networks and units 0.
constexpr FinsRoute kRoute{.plc = {.network = 0, .node = 0x0A, .unit = 0},
                           .gateway = {.network = 0, .node = 0x14, .unit = 0},
                           .gateway_count = 0x02};

constexpr std::array<std::uint8_t, kDmReadRequestSize> kFixtureARequestBytes{
    0x80, 0x00, 0x02, 0x00, 0x0A, 0x00, 0x00, 0x14, 0x00,
    0x01, 0x01, 0x01, 0x82, 0x71, 0x49, 0x00, 0x00, 0x02};
constexpr std::array<std::uint8_t, 18> kFixtureAResponseBytes{0xC0, 0x00, 0x02, 0x00, 0x14, 0x00,
                                                              0x00, 0x0A, 0x00, 0x01, 0x01, 0x01,
                                                              0x00, 0x00, 0x12, 0x34, 0xAB, 0xCD};

Bytes fixture_a_request()
{
    return {kFixtureARequestBytes.begin(), kFixtureARequestBytes.end()};
}

Bytes fixture_a_response()
{
    return {kFixtureAResponseBytes.begin(), kFixtureAResponseBytes.end()};
}

constexpr std::uint16_t kD29001 = 29001; // 0x7149
constexpr std::uint16_t kD29005 = 29005; // 0x714D

ExpectedDmResponse expect(std::uint8_t sid, std::uint16_t words)
{
    return ExpectedDmResponse{.route = kRoute, .sid = sid, .word_count = words};
}

ResponseClassification classify_bytes(const Bytes& datagram, const ExpectedDmResponse& expected,
                                      std::vector<std::uint16_t>& out)
{
    return classify_dm_read_response(datagram, expected, out);
}

// A response to `expected` with the given end code and data bytes (helper for mutations).
Bytes response(std::uint8_t sid, std::uint16_t end_code, const Bytes& data)
{
    Bytes bytes{0xC0,
                0x00,
                0x02,
                0x00,
                0x14,
                0x00,
                0x00,
                0x0A,
                0x00,
                sid,
                0x01,
                0x01,
                static_cast<std::uint8_t>(end_code >> 8U),
                static_cast<std::uint8_t>(end_code & 0xFFU)};
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

// ---- Compile-time helpers -------------------------------------------------------------------

static_assert(word_from_bytes(0x12, 0x34) == 0x1234);
static_assert(word_from_bytes(0xAB, 0xCD) == 0xABCD);
static_assert(as_int16(0xFFFE) == -2);
static_assert(as_int16(0x8000) == -32768);
static_assert(as_int16(0x7FFF) == 32767);
static_assert(as_int16(0x0000) == 0);

// ---- Encoding ------------------------------------------------------------------------------

FINS_TEST(FinsFrame, HeaderFieldsAreEncodedInWireOrder)
{
    const FinsHeader header{.icf = 0x80,
                            .rsv = 0x00,
                            .gct = 0x02,
                            .destination = {.network = 1, .node = 2, .unit = 3},
                            .source = {.network = 4, .node = 5, .unit = 6},
                            .sid = 0x7F};
    const auto bytes = encode_header(header);
    const std::array<std::uint8_t, kHeaderSize> expected{0x80, 0x00, 0x02, 1, 2, 3, 4, 5, 6, 0x7F};
    CHECK_SAME(bytes, expected);
}

FINS_TEST(FinsFrame, RequestHeaderUsesRouteAndSid)
{
    const auto header = make_request_header(kRoute, 0x33);
    CHECK_EQ(header.icf, 0x80);
    CHECK_EQ(header.rsv, 0x00);
    CHECK_EQ(header.gct, 0x02);
    CHECK_SAME(header.destination, kRoute.plc);
    CHECK_SAME(header.source, kRoute.gateway);
    CHECK_EQ(header.sid, 0x33);
}

FINS_TEST(FinsFrame, EncodesFixtureARequestExactly)
{
    const auto frame = encode_dm_read_request(make_request_header(kRoute, 0x01), kD29001, 2);
    CHECK_EQ(frame.size(), 18U);
    CHECK_SAME(Bytes(frame.begin(), frame.end()), fixture_a_request());
}

FINS_TEST(FinsFrame, EncodesFixtureBCommandBody)
{
    const auto frame = encode_dm_read_request(make_request_header(kRoute, 0x01), kD29005, 1);
    const Bytes body(frame.begin() + kHeaderSize, frame.end());
    CHECK_SAME(body, (Bytes{0x01, 0x01, 0x82, 0x71, 0x4D, 0x00, 0x00, 0x01}));
}

FINS_TEST(FinsFrame, EncodesNonDefaultRoutingFields)
{
    const FinsRoute route{.plc = {.network = 3, .node = 0xFE, .unit = 0x10},
                          .gateway = {.network = 127, .node = 1, .unit = 0xFB},
                          .gateway_count = 0x07};
    const auto frame = encode_dm_read_request(make_request_header(route, 0xFF), 0xFFFF, 0x03E7);
    CHECK_SAME(Bytes(frame.begin(), frame.end()),
               (Bytes{0x80, 0x00, 0x07, 3, 0xFE, 0x10, 127, 1, 0xFB, 0xFF, 0x01, 0x01, 0x82, 0xFF,
                      0xFF, 0x00, 0x03, 0xE7}));
}

// ---- Request validation --------------------------------------------------------------------

FINS_TEST(FinsFrame, ValidatesDmReadRequests)
{
    const DmReadLimits defaults{};
    CHECK(!validate_dm_read(kD29001, 2, defaults).has_value());
    CHECK(!validate_dm_read(0, 1, defaults).has_value());
    CHECK(!validate_dm_read(0, kMaxDmWordsPerRead, defaults).has_value());
    // Last word of the default DM area, and one past it.
    CHECK(!validate_dm_read(32'767, 1, defaults).has_value());
    CHECK_SAME(validate_dm_read(32'767, 2, defaults), std::optional{RequestError::OutOfDmArea});
    CHECK_SAME(validate_dm_read(32'768, 1, defaults), std::optional{RequestError::OutOfDmArea});

    CHECK_SAME(validate_dm_read(0, 0, defaults), std::optional{RequestError::ZeroCount});
    CHECK_SAME(validate_dm_read(0, kMaxDmWordsPerRead + 1, defaults),
               std::optional{RequestError::CountAboveLimit});
}

FINS_TEST(FinsFrame, ConfiguredLimitIsAppliedButNeverAboveTheHardCap)
{
    CHECK(!validate_dm_read(0, 10, {.max_words_per_read = 10, .dm_area_words = 100}).has_value());
    CHECK_SAME(validate_dm_read(0, 11, {.max_words_per_read = 10, .dm_area_words = 100}),
               std::optional{RequestError::CountAboveLimit});
    // A configured limit above the hard cap does not raise it.
    CHECK_SAME(validate_dm_read(0, 1000, {.max_words_per_read = 0xFFFF, .dm_area_words = 65'536}),
               std::optional{RequestError::CountAboveLimit});
}

FINS_TEST(FinsFrame, RejectsAddressOverflow)
{
    const DmReadLimits full{.max_words_per_read = kMaxDmWordsPerRead, .dm_area_words = 65'536};
    CHECK(!validate_dm_read(0xFFFF, 1, full).has_value()); // last address exactly
    CHECK_SAME(validate_dm_read(0xFFFF, 2, full), std::optional{RequestError::AddressOverflow});
    CHECK_SAME(validate_dm_read(0xFFF0, 100, full), std::optional{RequestError::AddressOverflow});
}

// ---- Response classification: success ------------------------------------------------------

FINS_TEST(FinsFrame, DecodesFixtureAResponse)
{
    std::vector<std::uint16_t> out(2, 0);
    const auto result = classify_bytes(fixture_a_response(), expect(0x01, 2), out);
    CHECK_SAME(result.disposition, ResponseDisposition::Accepted);
    CHECK_SAME(result.issue, ResponseIssue::None);
    CHECK_SAME(result.end_code, std::optional<std::uint16_t>{0x0000});
    CHECK_SAME(out, (std::vector<std::uint16_t>{0x1234, 0xABCD}));
    CHECK_EQ(out[0], 4660);
    CHECK_EQ(out[1], 43981);
}

FINS_TEST(FinsFrame, DecodesFixtureBUnsignedAndSigned)
{
    std::vector<std::uint16_t> out(1, 0);
    const auto result = classify_bytes(response(0x01, 0x0000, {0xFF, 0xFE}), expect(0x01, 1), out);
    CHECK_SAME(result.disposition, ResponseDisposition::Accepted);
    CHECK_EQ(out[0], 65534);
    CHECK_EQ(as_int16(out[0]), -2);
}

FINS_TEST(FinsFrame, AcceptsResponseIcfVariantsAndAnyGatewayCount)
{
    for (const std::uint8_t icf : {std::uint8_t{0xC0}, std::uint8_t{0xC1}, std::uint8_t{0x40}}) {
        for (const std::uint8_t gct :
             {std::uint8_t{0x00}, std::uint8_t{0x01}, std::uint8_t{0x07}}) {
            auto datagram = fixture_a_response();
            datagram[0] = icf;
            datagram[2] = gct;
            std::vector<std::uint16_t> out(2, 0);
            CHECK_SAME(classify_bytes(datagram, expect(0x01, 2), out).disposition,
                       ResponseDisposition::Accepted);
        }
    }
}

// ---- Response classification: negative cases (TEST_VECTORS.md table) ------------------------

struct NegativeCase
{
    const char* name;
    Bytes datagram;
    std::uint16_t words;
    ResponseDisposition disposition;
    ResponseIssue issue;
};

FINS_TEST(FinsFrame, ClassifiesNegativeCasesWithoutTouchingOutput)
{
    const auto mutate = [](std::size_t index, std::uint8_t value) {
        auto bytes = fixture_a_response();
        bytes[index] = value;
        return bytes;
    };
    const auto truncate = [](std::size_t size) {
        return Bytes(kFixtureAResponseBytes.begin(),
                     kFixtureAResponseBytes.begin() + static_cast<std::ptrdiff_t>(size));
    };
    auto trailing = fixture_a_response();
    trailing.push_back(0x00);

    using enum ResponseDisposition;
    using enum ResponseIssue;
    const std::vector<NegativeCase> cases{
        {"empty datagram", {}, 2, Foreign, TooShortForHeader},
        {"9 bytes", truncate(9), 2, Foreign, TooShortForHeader},
        {"request echoed back (ICF 0x80)", fixture_a_request(), 2, Foreign, NotAResponse},
        {"SID differs", mutate(9, 0x02), 2, Foreign, SidMismatch},
        {"DNA differs", mutate(3, 0x01), 2, Foreign, RouteMismatch},
        {"DA1 is not the gateway node", mutate(4, 0x15), 2, Foreign, RouteMismatch},
        {"DA2 differs", mutate(5, 0x01), 2, Foreign, RouteMismatch},
        {"SNA differs", mutate(6, 0x01), 2, Foreign, RouteMismatch},
        {"SA1 is not the PLC node", mutate(7, 0x0B), 2, Foreign, RouteMismatch},
        {"SA2 differs", mutate(8, 0x01), 2, Foreign, RouteMismatch},
        {"command echo 01 02", mutate(11, 0x02), 2, Foreign, CommandMismatch},
        {"command echo 05 01", mutate(10, 0x05), 2, Foreign, CommandMismatch},
        {"10 bytes (header only)", truncate(10), 2, Malformed, Truncated},
        {"11 bytes", truncate(11), 2, Malformed, Truncated},
        {"13 bytes", truncate(13), 2, Malformed, Truncated},
        {"14 bytes, no data", truncate(14), 2, Malformed, LengthMismatch},
        {"one word for count 2", truncate(16), 2, Malformed, LengthMismatch},
        {"odd byte count", truncate(17), 2, Malformed, LengthMismatch},
        {"trailing byte", trailing, 2, Malformed, LengthMismatch},
        {"two words for count 1", fixture_a_response(), 1, Malformed, LengthMismatch},
        {"nonzero end code 12 34", response(0x01, 0x1234, {}), 2, EndCodeError, NonZeroEndCode},
    };
    for (const auto& test : cases) {
        std::vector<std::uint16_t> out(test.words, 0x5A5A);
        const auto result = classify_bytes(test.datagram, expect(0x01, test.words), out);
        if (result.disposition != test.disposition || result.issue != test.issue) {
            ::ieg::fins::testing::report_failure(__FILE__, __LINE__,
                                                 std::string{test.name} + ": got " +
                                                     std::string{to_string(result.disposition)} +
                                                     "/" + std::string{to_string(result.issue)});
        }
        CHECK_SAME(out, std::vector<std::uint16_t>(test.words, 0x5A5A));
    }
}

FINS_TEST(FinsFrame, NonZeroEndCodeIsKeptRawAndWinsOverPayload)
{
    std::vector<std::uint16_t> out(2, 0);
    // A failure end code with (irrelevant) data bytes is still a failure.
    const auto result =
        classify_bytes(response(0x01, 0x1234, {0x12, 0x34, 0xAB, 0xCD}), expect(0x01, 2), out);
    CHECK_SAME(result.disposition, ResponseDisposition::EndCodeError);
    CHECK_SAME(result.end_code, std::optional<std::uint16_t>{0x1234});
    CHECK_SAME(out, (std::vector<std::uint16_t>{0, 0}));
    // Only the two-byte field counts: 00 01 and 01 00 are both failures.
    CHECK_SAME(classify_bytes(response(0x01, 0x0001, {}), expect(0x01, 2), out).end_code,
               std::optional<std::uint16_t>{0x0001});
    CHECK_SAME(classify_bytes(response(0x01, 0x0100, {}), expect(0x01, 2), out).end_code,
               std::optional<std::uint16_t>{0x0100});
}

FINS_TEST(FinsFrame, ForeignChecksTakePrecedenceOverEndCode)
{
    // A failure from another request (other SID) must not be attributed to this one.
    std::vector<std::uint16_t> out(2, 0);
    const auto result = classify_bytes(response(0x02, 0x1234, {}), expect(0x01, 2), out);
    CHECK_SAME(result.disposition, ResponseDisposition::Foreign);
    CHECK_SAME(result.issue, ResponseIssue::SidMismatch);
    CHECK(!result.end_code.has_value());
}

FINS_TEST(FinsFrame, TwelveByteResponseWithOtherCommandIsForeign)
{
    auto datagram = Bytes(kFixtureAResponseBytes.begin(), kFixtureAResponseBytes.begin() + 12);
    datagram[11] = 0x02;
    std::vector<std::uint16_t> out(2, 0);
    CHECK_SAME(classify_bytes(datagram, expect(0x01, 2), out).issue,
               ResponseIssue::CommandMismatch);
}

FINS_TEST(FinsFrame, UndersizedOutputBufferIsNeverOverrun)
{
    std::vector<std::uint16_t> out(1, 0x5A5A);
    const auto result = classify_dm_read_response(fixture_a_response(), expect(0x01, 2),
                                                  std::span<std::uint16_t>{out});
    CHECK_SAME(result.disposition, ResponseDisposition::Malformed);
    CHECK_EQ(out[0], 0x5A5A);
}

// ---- Stable diagnostic strings --------------------------------------------------------------

FINS_TEST(FinsFrame, DiagnosticStringsAreStable)
{
    CHECK_SAME(to_string(RequestError::ZeroCount), std::string_view{"zero_count"});
    CHECK_SAME(to_string(RequestError::CountAboveLimit), std::string_view{"count_above_limit"});
    CHECK_SAME(to_string(RequestError::AddressOverflow), std::string_view{"address_overflow"});
    CHECK_SAME(to_string(RequestError::OutOfDmArea), std::string_view{"out_of_dm_area"});
    CHECK_SAME(to_string(ResponseIssue::SidMismatch), std::string_view{"sid_mismatch"});
    CHECK_SAME(to_string(ResponseIssue::LengthMismatch), std::string_view{"length_mismatch"});
    CHECK_SAME(to_string(ResponseDisposition::EndCodeError), std::string_view{"end_code_error"});
    CHECK_SAME(to_string(FinsErrorKind::Timeout), std::string_view{"timeout"});
    CHECK_SAME(to_string(FinsErrorKind::MalformedResponse), std::string_view{"malformed_response"});

    CHECK_SAME(diagnostic(FinsError{.kind = FinsErrorKind::EndCode,
                                    .end_code = 0x1234,
                                    .system_errno = std::nullopt,
                                    .detail = {}}),
               std::string{"fins_end_code_0x1234"});
    CHECK_SAME(diagnostic(FinsError{.kind = FinsErrorKind::EndCode,
                                    .end_code = 0x000B,
                                    .system_errno = std::nullopt,
                                    .detail = {}}),
               std::string{"fins_end_code_0x000B"});
    CHECK_SAME(diagnostic(FinsError{.kind = FinsErrorKind::Timeout,
                                    .end_code = std::nullopt,
                                    .system_errno = std::nullopt,
                                    .detail = "x"}),
               std::string{"timeout"});
}

FINS_TEST(FinsFrame, ResultAccessorsEnforcePreconditions)
{
    const auto ok = DmReadResult::success(
        DmReadInfo{.start = 1, .count = 2, .sid = 3, .discarded_datagrams = 0});
    CHECK(ok.ok());
    CHECK_EQ(ok.value().count, 2);
    bool threw = false;
    try {
        static_cast<void>(ok.error());
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
}

} // namespace

FINS_TEST_MAIN()
