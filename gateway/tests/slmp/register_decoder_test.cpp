// D-register value decoders: every type, both word orders, bits, two's complement edges, IEEE 754
// special values, scaling, option and range validation, block bounds, and the fixture response
// decoded end to end (codec + decoder).
#include "ieg/slmp/register_decoder.hpp"
#include "ieg/slmp/slmp_frame.hpp"
#include "slmp/slmp_test_harness.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace ieg::slmp;
using ieg::domain::TelemetryValue;

RegisterPoint make(std::uint32_t address, DataType type,
                   std::optional<WordOrder> order = std::nullopt,
                   std::optional<std::uint8_t> bit = std::nullopt,
                   std::optional<double> scale = std::nullopt)
{
    return RegisterPoint{
        .address = address, .type = type, .word_order = order, .bit = bit, .scale = scale};
}

// The decoded value, or nullopt on failure.
std::optional<TelemetryValue> value_of(const RegisterPoint& point,
                                       const std::vector<std::uint16_t>& words,
                                       std::uint32_t start = 100)
{
    const auto result = decode(point, RegisterBlock{.start = start, .words = words});
    return result.ok() ? std::optional{result.value()} : std::nullopt;
}

std::optional<DecodeError> error_of(const RegisterPoint& point,
                                    const std::vector<std::uint16_t>& words,
                                    std::uint32_t start = 100)
{
    const auto result = decode(point, RegisterBlock{.start = start, .words = words});
    return result.ok() ? std::nullopt : std::optional{result.error()};
}

std::pair<std::uint16_t, std::uint16_t> split(std::uint32_t value)
{
    return {static_cast<std::uint16_t>(value >> 16U), static_cast<std::uint16_t>(value & 0xFFFFU)};
}

constexpr auto kHigh = WordOrder::HighWordFirst;
constexpr auto kLow = WordOrder::LowWordFirst;

// ---- 16-bit types and bits ---------------------------------------------------------------------

SLMP_TEST(RegisterDecoder, DecodesSixteenBitTypes)
{
    const std::vector<std::uint16_t> words{0x0000, 0x7FFF, 0x8000, 0xFFFF, 0x1234};
    CHECK_SAME(value_of(make(100, DataType::UInt16), words),
               std::optional<TelemetryValue>{std::uint64_t{0}});
    CHECK_SAME(value_of(make(103, DataType::UInt16), words),
               std::optional<TelemetryValue>{std::uint64_t{65535}});
    CHECK_SAME(value_of(make(101, DataType::Int16), words),
               std::optional<TelemetryValue>{std::int64_t{32767}});
    CHECK_SAME(value_of(make(102, DataType::Int16), words),
               std::optional<TelemetryValue>{std::int64_t{-32768}});
    CHECK_SAME(value_of(make(103, DataType::Int16), words),
               std::optional<TelemetryValue>{std::int64_t{-1}});
    CHECK_SAME(value_of(make(104, DataType::UInt16), words),
               std::optional<TelemetryValue>{std::uint64_t{0x1234}});
}

SLMP_TEST(RegisterDecoder, DecodesEveryBitOfAWord)
{
    const std::vector<std::uint16_t> words{0x8001};
    for (std::uint8_t bit = 0; bit <= kMaxBitIndex; ++bit) {
        const bool expected = bit == 0 || bit == 15;
        CHECK_SAME(value_of(make(100, DataType::Bool, std::nullopt, bit), words),
                   std::optional<TelemetryValue>{expected});
    }
}

// ---- 32-bit types ------------------------------------------------------------------------------

SLMP_TEST(RegisterDecoder, CombinesWordsInTheConfiguredOrder)
{
    // D100 = 0x1234, D101 = 0x5678.
    const std::vector<std::uint16_t> words{0x1234, 0x5678};
    CHECK_SAME(value_of(make(100, DataType::UInt32, kHigh), words),
               std::optional<TelemetryValue>{std::uint64_t{0x12345678}});
    CHECK_SAME(value_of(make(100, DataType::UInt32, kLow), words),
               std::optional<TelemetryValue>{std::uint64_t{0x56781234}});
}

SLMP_TEST(RegisterDecoder, DecodesSignedThirtyTwoBitEdges)
{
    struct Case
    {
        std::uint32_t raw;
        std::int64_t expected;
    };
    for (const auto& test : {Case{0x7FFF'FFFF, 2'147'483'647}, Case{0x8000'0000, -2'147'483'648},
                             Case{0xFFFF'FFFF, -1}, Case{0xFFFE'0000, -131'072}}) {
        const auto [high, low] = split(test.raw);
        CHECK_SAME(value_of(make(100, DataType::Int32, kHigh), {high, low}),
                   std::optional<TelemetryValue>{test.expected});
        CHECK_SAME(value_of(make(100, DataType::Int32, kLow), {low, high}),
                   std::optional<TelemetryValue>{test.expected});
    }
    CHECK_SAME(value_of(make(100, DataType::UInt32, kLow), {0xFFFF, 0xFFFF}),
               std::optional<TelemetryValue>{std::uint64_t{0xFFFF'FFFF}});
}

SLMP_TEST(RegisterDecoder, DecodesFloat32AndRejectsNonFiniteValues)
{
    const auto bits = std::bit_cast<std::uint32_t>(123.5F);
    const auto [high, low] = split(bits);
    CHECK_SAME(value_of(make(100, DataType::Float32, kHigh), {high, low}),
               std::optional<TelemetryValue>{123.5});
    CHECK_SAME(value_of(make(100, DataType::Float32, kLow), {low, high}),
               std::optional<TelemetryValue>{123.5});
    // -0.0 and the smallest subnormal are finite and published as such.
    CHECK_SAME(value_of(make(100, DataType::Float32, kHigh), {0x8000, 0x0000}),
               std::optional<TelemetryValue>{-0.0});
    const auto subnormal = value_of(make(100, DataType::Float32, kHigh), {0x0000, 0x0001});
    CHECK(subnormal.has_value());

    for (const std::uint32_t special : {0x7F80'0000U, 0xFF80'0000U, 0x7FC0'0000U, 0x7F80'0001U}) {
        const auto [h, l] = split(special);
        CHECK_SAME(error_of(make(100, DataType::Float32, kHigh), {h, l}),
                   std::optional{DecodeError::NonFiniteValue});
    }
}

// ---- Scaling -----------------------------------------------------------------------------------

SLMP_TEST(RegisterDecoder, ScalesToDouble)
{
    CHECK_SAME(value_of(make(100, DataType::UInt16, std::nullopt, std::nullopt, 0.1), {1234}),
               std::optional<TelemetryValue>{1234 * 0.1});
    CHECK_SAME(value_of(make(100, DataType::Int16, std::nullopt, std::nullopt, 0.5), {0xFFFE}),
               std::optional<TelemetryValue>{-1.0});
    CHECK_SAME(value_of(make(100, DataType::Int16, std::nullopt, std::nullopt, -2.0), {3}),
               std::optional<TelemetryValue>{-6.0});
    // Scale 1 still changes the published type to double.
    CHECK_SAME(value_of(make(100, DataType::UInt32, kHigh, std::nullopt, 1.0), {0x0001, 0x0000}),
               std::optional<TelemetryValue>{65536.0});
    // A scaled result that overflows double is rejected, not published as infinity.
    const auto max_bits = std::bit_cast<std::uint32_t>(std::numeric_limits<float>::max());
    const auto [high, low] = split(max_bits);
    CHECK_SAME(error_of(make(100, DataType::Float32, kHigh, std::nullopt,
                             std::numeric_limits<double>::max()),
                        {high, low}),
               std::optional{DecodeError::NonFiniteValue});
}

// ---- Options and range -------------------------------------------------------------------------

SLMP_TEST(RegisterDecoder, ValidatesPointOptions)
{
    CHECK_SAME(validate_point(make(0, DataType::UInt16)), std::optional<DecodeError>{});
    CHECK_SAME(validate_point(make(0, DataType::Float32, kLow)), std::optional<DecodeError>{});
    CHECK_SAME(validate_point(make(0, DataType::Bool, std::nullopt, 15)),
               std::optional<DecodeError>{});

    CHECK_SAME(validate_point(make(0, DataType::UInt32)),
               std::optional{DecodeError::InvalidWordOrder});
    CHECK_SAME(validate_point(make(0, DataType::UInt16, kHigh)),
               std::optional{DecodeError::InvalidWordOrder});
    CHECK_SAME(validate_point(make(0, DataType::Bool, kHigh, 1)),
               std::optional{DecodeError::InvalidWordOrder});
    CHECK_SAME(validate_point(make(0, DataType::Bool)), std::optional{DecodeError::InvalidBit});
    CHECK_SAME(validate_point(make(0, DataType::Bool, std::nullopt, 16)),
               std::optional{DecodeError::InvalidBit});
    CHECK_SAME(validate_point(make(0, DataType::Int16, std::nullopt, 3)),
               std::optional{DecodeError::InvalidBit});
    CHECK_SAME(validate_point(make(0, DataType::Int16, std::nullopt, std::nullopt, 0.0)),
               std::optional{DecodeError::InvalidScale});
    CHECK_SAME(validate_point(make(0, DataType::Int16, std::nullopt, std::nullopt,
                                   std::numeric_limits<double>::infinity())),
               std::optional{DecodeError::InvalidScale});
    CHECK_SAME(validate_point(make(0, DataType::Int16, std::nullopt, std::nullopt,
                                   std::numeric_limits<double>::quiet_NaN())),
               std::optional{DecodeError::InvalidScale});
    CHECK_SAME(validate_point(make(0, DataType::Bool, std::nullopt, 0, 2.0)),
               std::optional{DecodeError::InvalidScale});

    // decode() reports option problems before data problems.
    CHECK_SAME(error_of(make(100, DataType::UInt32), {}),
               std::optional{DecodeError::InvalidWordOrder});
}

SLMP_TEST(RegisterDecoder, ValidatesPointRangeAgainstTheLimits)
{
    const DReadLimits defaults{}; // D0..D7999, 960 words per read
    CHECK_SAME(validate_point_range(make(7999, DataType::UInt16), defaults),
               std::optional<RequestError>{});
    CHECK_SAME(validate_point_range(make(7998, DataType::Int32, kLow), defaults),
               std::optional<RequestError>{});
    CHECK_SAME(validate_point_range(make(7999, DataType::Int32, kLow), defaults),
               std::optional{RequestError::OutOfDArea});
    CHECK_SAME(validate_point_range(make(8000, DataType::Bool, std::nullopt, 0), defaults),
               std::optional{RequestError::OutOfDArea});

    const DReadLimits large{.max_words_per_read = 960, .d_area_words = kMaxDAreaWords};
    CHECK_SAME(validate_point_range(make(kMaxHeadDevice, DataType::UInt16), large),
               std::optional<RequestError>{});
    CHECK_SAME(validate_point_range(make(kMaxHeadDevice, DataType::Float32, kHigh), large),
               std::optional{RequestError::AddressOverflow});

    // A 32-bit point needs at least two words per read.
    const DReadLimits one_word{.max_words_per_read = 1, .d_area_words = 8000};
    CHECK_SAME(validate_point_range(make(0, DataType::UInt32, kHigh), one_word),
               std::optional{RequestError::CountAboveLimit});
    CHECK_SAME(validate_point_range(make(0, DataType::UInt16), one_word),
               std::optional<RequestError>{});
}

SLMP_TEST(RegisterDecoder, ChecksBlockBounds)
{
    const std::vector<std::uint16_t> words{1, 2, 3};
    // Block D100..D102.
    CHECK_SAME(error_of(make(99, DataType::UInt16), words),
               std::optional{DecodeError::InsufficientData});
    CHECK_SAME(error_of(make(103, DataType::UInt16), words),
               std::optional{DecodeError::InsufficientData});
    CHECK_SAME(error_of(make(102, DataType::UInt32, kHigh), words),
               std::optional{DecodeError::InsufficientData}); // straddles the end
    CHECK_SAME(error_of(make(100, DataType::UInt16), {}),
               std::optional{DecodeError::InsufficientData});
    CHECK_SAME(value_of(make(101, DataType::UInt32, kHigh), words),
               std::optional<TelemetryValue>{std::uint64_t{0x0002'0003}});
    // Addresses above 16 bits.
    CHECK_SAME(value_of(make(0x12'3457, DataType::UInt16), words, 0x12'3456),
               std::optional<TelemetryValue>{std::uint64_t{2}});
}

// ---- End to end: response frame -> words -> values ---------------------------------------------

SLMP_TEST(RegisterDecoder, DecodesAResponseFrameEndToEnd)
{
    // D200..D203: int16 -2, float32 1.5 (low word first at D201/D202), bit 3 of D203.
    const auto bits = std::bit_cast<std::uint32_t>(1.5F);
    const auto [high, low] = split(bits);
    const std::vector<std::uint8_t> frame{0xD0,
                                          0x00,
                                          0x00,
                                          0xFF,
                                          0xFF,
                                          0x03,
                                          0x00,
                                          0x0A,
                                          0x00, // header, data length 10
                                          0x00,
                                          0x00, // end code
                                          0xFE,
                                          0xFF, // D200 = 0xFFFE
                                          static_cast<std::uint8_t>(low & 0xFFU),
                                          static_cast<std::uint8_t>(low >> 8U), // D201
                                          static_cast<std::uint8_t>(high & 0xFFU),
                                          static_cast<std::uint8_t>(high >> 8U), // D202
                                          0x08,
                                          0x00}; // D203
    std::vector<std::uint16_t> words(4, 0);
    const auto classification =
        classify_d_read_response(frame, {.route = SlmpRoute{}, .word_count = 4}, words);
    REQUIRE(classification.disposition == ResponseDisposition::Accepted);
    CHECK_SAME(value_of(make(200, DataType::Int16), words, 200),
               std::optional<TelemetryValue>{std::int64_t{-2}});
    CHECK_SAME(value_of(make(201, DataType::Float32, kLow), words, 200),
               std::optional<TelemetryValue>{1.5});
    CHECK_SAME(value_of(make(203, DataType::Bool, std::nullopt, 3), words, 200),
               std::optional<TelemetryValue>{true});
    CHECK_SAME(value_of(make(203, DataType::Bool, std::nullopt, 2), words, 200),
               std::optional<TelemetryValue>{false});
}

// ---- Names -------------------------------------------------------------------------------------

SLMP_TEST(RegisterDecoder, NamesAreStable)
{
    CHECK_SAME(to_string(DataType::Bool), std::string_view{"bool"});
    CHECK_SAME(to_string(DataType::UInt16), std::string_view{"uint16"});
    CHECK_SAME(to_string(DataType::Int16), std::string_view{"int16"});
    CHECK_SAME(to_string(DataType::UInt32), std::string_view{"uint32"});
    CHECK_SAME(to_string(DataType::Int32), std::string_view{"int32"});
    CHECK_SAME(to_string(DataType::Float32), std::string_view{"float32"});
    CHECK_SAME(to_string(kHigh), std::string_view{"high_word_first"});
    CHECK_SAME(to_string(kLow), std::string_view{"low_word_first"});
    CHECK_SAME(decode_diagnostic(DecodeError::InsufficientData),
               std::string{"decode_insufficient_data"});
    CHECK_SAME(decode_diagnostic(DecodeError::InvalidWordOrder),
               std::string{"decode_invalid_word_order"});
    CHECK_SAME(decode_diagnostic(DecodeError::InvalidBit), std::string{"decode_invalid_bit"});
    CHECK_SAME(decode_diagnostic(DecodeError::InvalidScale), std::string{"decode_invalid_scale"});
    CHECK_SAME(decode_diagnostic(DecodeError::NonFiniteValue),
               std::string{"decode_non_finite_value"});
    CHECK_EQ(word_width(DataType::Bool), 1);
    CHECK_EQ(word_width(DataType::Int16), 1);
    CHECK_EQ(word_width(DataType::Float32), 2);
}

SLMP_TEST(RegisterDecoder, ResultAccessorsEnforceTheirPreconditions)
{
    const auto ok = DecodeResult::success(true);
    const auto failed = DecodeResult::failure(DecodeError::InvalidBit);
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
