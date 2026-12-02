// DM word decoders: types, word orders, bits, scaling, option validation and block bounds.

#include "fins/fins_test_harness.hpp"
#include "ieg/fins/dm_decoder.hpp"
#include "ieg/fins/fins_frame.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace ieg::fins;
using ieg::domain::TelemetryValue;

DmPoint point(std::uint16_t address, DmDataType type)
{
    return DmPoint{.address = address,
                   .type = type,
                   .word_order = std::nullopt,
                   .bit = std::nullopt,
                   .scale = std::nullopt};
}

DmPoint wide(std::uint16_t address, DmDataType type, WordOrder order)
{
    auto p = point(address, type);
    p.word_order = order;
    return p;
}

DmPoint bit_point(std::uint16_t address, std::uint8_t bit)
{
    auto p = point(address, DmDataType::Bool);
    p.bit = bit;
    return p;
}

DmPoint scaled(DmPoint p, double scale)
{
    p.scale = scale;
    return p;
}

// Decodes `p` from words starting at D`start`.
DmDecodeResult decode_words(const DmPoint& p, std::uint16_t start,
                            const std::vector<std::uint16_t>& words)
{
    return decode(p, DmBlock{.start = start, .words = words});
}

std::optional<TelemetryValue> value_of(const DmDecodeResult& result)
{
    return result.ok() ? std::optional{result.value()} : std::nullopt;
}

std::optional<DmDecodeError> error_of(const DmDecodeResult& result)
{
    return result.ok() ? std::nullopt : std::optional{result.error()};
}

double float_bits(std::uint32_t bits)
{
    return static_cast<double>(std::bit_cast<float>(bits));
}

// ---- 16-bit types and bits -------------------------------------------------------------------

FINS_TEST(DmDecoder, SixteenBitTypes)
{
    const std::vector<std::uint16_t> words{0xFFFE, 0x1234};
    CHECK_SAME(value_of(decode_words(point(100, DmDataType::UInt16), 100, words)),
               std::optional<TelemetryValue>{std::uint64_t{65534}});
    CHECK_SAME(value_of(decode_words(point(100, DmDataType::Int16), 100, words)),
               std::optional<TelemetryValue>{std::int64_t{-2}});
    CHECK_SAME(value_of(decode_words(point(101, DmDataType::Int16), 100, words)),
               std::optional<TelemetryValue>{std::int64_t{0x1234}});
    CHECK_SAME(value_of(decode_words(point(100, DmDataType::Int16), 100, {0x8000})),
               std::optional<TelemetryValue>{std::int64_t{-32768}});
}

FINS_TEST(DmDecoder, BitsOfAWord)
{
    const std::vector<std::uint16_t> words{0x8001}; // bits 15 and 0 set
    CHECK_SAME(value_of(decode_words(bit_point(7, 0), 7, words)),
               std::optional<TelemetryValue>{true});
    CHECK_SAME(value_of(decode_words(bit_point(7, 1), 7, words)),
               std::optional<TelemetryValue>{false});
    CHECK_SAME(value_of(decode_words(bit_point(7, 14), 7, words)),
               std::optional<TelemetryValue>{false});
    CHECK_SAME(value_of(decode_words(bit_point(7, 15), 7, words)),
               std::optional<TelemetryValue>{true});
}

// ---- 32-bit types and word order ---------------------------------------------------------------

FINS_TEST(DmDecoder, ThirtyTwoBitWordOrders)
{
    // D200 = 0x0001, D201 = 0x0002
    const std::vector<std::uint16_t> words{0x0001, 0x0002};
    CHECK_SAME(
        value_of(decode_words(wide(200, DmDataType::UInt32, WordOrder::HighWordFirst), 200, words)),
        std::optional<TelemetryValue>{std::uint64_t{0x00010002}});
    CHECK_SAME(
        value_of(decode_words(wide(200, DmDataType::UInt32, WordOrder::LowWordFirst), 200, words)),
        std::optional<TelemetryValue>{std::uint64_t{0x00020001}});

    const std::vector<std::uint16_t> negative{0xFFFF, 0xFFFE}; // -2 when high word first
    CHECK_SAME(
        value_of(decode_words(wide(0, DmDataType::Int32, WordOrder::HighWordFirst), 0, negative)),
        std::optional<TelemetryValue>{std::int64_t{-2}});
    CHECK_SAME(
        value_of(decode_words(wide(0, DmDataType::Int32, WordOrder::LowWordFirst), 0, negative)),
        std::optional<TelemetryValue>{std::int64_t{std::bit_cast<std::int32_t>(0xFFFEFFFFU)}});
    CHECK_SAME(value_of(decode_words(wide(0, DmDataType::UInt32, WordOrder::HighWordFirst), 0,
                                     {0xFFFF, 0xFFFF})),
               std::optional<TelemetryValue>{std::uint64_t{0xFFFFFFFFU}});
}

FINS_TEST(DmDecoder, Float32InBothWordOrders)
{
    // 0x40490FDB ~ 3.14159 (same example as the Modbus design document).
    CHECK_SAME(value_of(decode_words(wide(10, DmDataType::Float32, WordOrder::HighWordFirst), 10,
                                     {0x4049, 0x0FDB})),
               std::optional<TelemetryValue>{float_bits(0x40490FDB)});
    // Low word first: D10 holds bits 15..0 (the order must still be confirmed per PLC program).
    CHECK_SAME(value_of(decode_words(wide(10, DmDataType::Float32, WordOrder::LowWordFirst), 10,
                                     {0x0FDB, 0x4049})),
               std::optional<TelemetryValue>{float_bits(0x40490FDB)});
}

FINS_TEST(DmDecoder, NonFiniteFloatsAreRejected)
{
    const auto f = wide(0, DmDataType::Float32, WordOrder::HighWordFirst);
    CHECK_SAME(error_of(decode_words(f, 0, {0x7FC0, 0x0000})),
               std::optional{DmDecodeError::NonFiniteValue}); // NaN
    CHECK_SAME(error_of(decode_words(f, 0, {0x7F80, 0x0000})),
               std::optional{DmDecodeError::NonFiniteValue}); // +inf
    CHECK_SAME(error_of(decode_words(f, 0, {0xFF80, 0x0000})),
               std::optional{DmDecodeError::NonFiniteValue}); // -inf
}

// ---- Scaling
// -------------------------------------------------------------------------------------

FINS_TEST(DmDecoder, ScaleProducesDoubles)
{
    CHECK_SAME(value_of(decode_words(scaled(point(0, DmDataType::UInt16), 0.1), 0, {1234})),
               std::optional<TelemetryValue>{1234 * 0.1});
    CHECK_SAME(value_of(decode_words(scaled(point(0, DmDataType::Int16), 0.5), 0, {0xFFFE})),
               std::optional<TelemetryValue>{-1.0});
    CHECK_SAME(value_of(decode_words(scaled(point(0, DmDataType::UInt16), 1.0), 0, {7})),
               std::optional<TelemetryValue>{7.0}); // scale 1 still publishes a double
    CHECK_SAME(
        value_of(decode_words(scaled(wide(0, DmDataType::Int32, WordOrder::HighWordFirst), -0.01),
                              0, {0x0000, 0x2710})),
        std::optional<TelemetryValue>{10000 * -0.01});
}

FINS_TEST(DmDecoder, ScaledOverflowIsRejected)
{
    // Largest finite float times 1e300 overflows a double.
    const auto f = scaled(wide(0, DmDataType::Float32, WordOrder::HighWordFirst), 1e300);
    CHECK_SAME(error_of(decode_words(f, 0, {0x7F7F, 0xFFFF})),
               std::optional{DmDecodeError::NonFiniteValue});
}

// ---- Option validation
// ----------------------------------------------------------------------------

FINS_TEST(DmDecoder, PointOptionsAreValidatedBeforeData)
{
    const std::vector<std::uint16_t> words{1, 2};
    const auto expect = [&words](DmPoint p, DmDecodeError error) {
        CHECK_SAME(validate_point(p), std::optional{error});
        CHECK_SAME(error_of(decode_words(p, p.address, words)), std::optional{error});
    };
    using enum DmDecodeError;
    expect(point(0, DmDataType::UInt32), InvalidWordOrder); // missing for 32-bit
    expect(wide(0, DmDataType::UInt16, WordOrder::HighWordFirst), InvalidWordOrder);
    auto bool_with_order = bit_point(0, 1);
    bool_with_order.word_order = WordOrder::LowWordFirst;
    expect(bool_with_order, InvalidWordOrder);
    expect(point(0, DmDataType::Bool), InvalidBit); // missing bit
    expect(bit_point(0, 16), InvalidBit);
    auto uint_with_bit = point(0, DmDataType::UInt16);
    uint_with_bit.bit = 3;
    expect(uint_with_bit, InvalidBit);
    expect(scaled(point(0, DmDataType::UInt16), 0.0), InvalidScale);
    expect(scaled(point(0, DmDataType::UInt16), std::numeric_limits<double>::quiet_NaN()),
           InvalidScale);
    expect(scaled(point(0, DmDataType::UInt16), std::numeric_limits<double>::infinity()),
           InvalidScale);
    expect(scaled(bit_point(0, 0), 2.0), InvalidScale);

    CHECK(!validate_point(point(0, DmDataType::Int16)).has_value());
    CHECK(!validate_point(bit_point(0, 15)).has_value());
    CHECK(!validate_point(scaled(wide(0, DmDataType::Float32, WordOrder::LowWordFirst), 2.5))
               .has_value());
}

// ---- Block bounds and DM range ------------------------------------------------------------------

FINS_TEST(DmDecoder, PointMustLieInsideTheBlock)
{
    const std::vector<std::uint16_t> words{0x0A, 0x0B, 0x0C}; // D29001..D29003
    CHECK_SAME(value_of(decode_words(point(29'003, DmDataType::UInt16), 29'001, words)),
               std::optional<TelemetryValue>{std::uint64_t{0x0C}});
    CHECK_SAME(value_of(decode_words(wide(29'002, DmDataType::UInt32, WordOrder::HighWordFirst),
                                     29'001, words)),
               std::optional<TelemetryValue>{std::uint64_t{0x000B000C}});
    using enum DmDecodeError;
    CHECK_SAME(error_of(decode_words(point(29'000, DmDataType::UInt16), 29'001, words)),
               std::optional{InsufficientData}); // before the block
    CHECK_SAME(error_of(decode_words(point(29'004, DmDataType::UInt16), 29'001, words)),
               std::optional{InsufficientData}); // after the block
    CHECK_SAME(error_of(decode_words(wide(29'003, DmDataType::UInt32, WordOrder::HighWordFirst),
                                     29'001, words)),
               std::optional{InsufficientData}); // second word missing
    CHECK_SAME(error_of(decode_words(point(0, DmDataType::UInt16), 0, {})),
               std::optional{InsufficientData});
}

FINS_TEST(DmDecoder, PointRangeUsesTheReadLimits)
{
    const DmReadLimits cj2{}; // 999 words per read, D0..D32767
    CHECK(!validate_point_range(point(32'767, DmDataType::UInt16), cj2).has_value());
    CHECK_SAME(
        validate_point_range(wide(32'767, DmDataType::UInt32, WordOrder::HighWordFirst), cj2),
        std::optional{RequestError::OutOfDmArea});
    CHECK_SAME(validate_point_range(point(32'768, DmDataType::Int16), cj2),
               std::optional{RequestError::OutOfDmArea});
    const DmReadLimits full{.max_words_per_read = kMaxDmWordsPerRead, .dm_area_words = 65'536};
    CHECK_SAME(
        validate_point_range(wide(0xFFFF, DmDataType::Int32, WordOrder::HighWordFirst), full),
        std::optional{RequestError::AddressOverflow});
    const DmReadLimits one_word{.max_words_per_read = 1, .dm_area_words = 32'768};
    CHECK_SAME(
        validate_point_range(wide(0, DmDataType::Float32, WordOrder::HighWordFirst), one_word),
        std::optional{RequestError::CountAboveLimit});
}

// ---- From a FINS response to values
// ---------------------------------------------------------------

FINS_TEST(DmDecoder, DecodesTheWordsOfFixtureA)
{
    // TEST_VECTORS.md fixture A: D29001..D29002 = 0x1234, 0xABCD.
    constexpr FinsRoute route{.plc = {.network = 0, .node = 0x0A, .unit = 0},
                              .gateway = {.network = 0, .node = 0x14, .unit = 0},
                              .gateway_count = 0x02};
    constexpr std::array<std::uint8_t, 18> response{0xC0, 0x00, 0x02, 0x00, 0x14, 0x00,
                                                    0x00, 0x0A, 0x00, 0x01, 0x01, 0x01,
                                                    0x00, 0x00, 0x12, 0x34, 0xAB, 0xCD};
    std::vector<std::uint16_t> words(2, 0);
    REQUIRE(classify_dm_read_response(
                response, ExpectedDmResponse{.route = route, .sid = 1, .word_count = 2}, words)
                .disposition == ResponseDisposition::Accepted);
    const DmBlock block{.start = 29'001, .words = words};
    CHECK_SAME(value_of(decode(point(29'002, DmDataType::UInt16), block)),
               std::optional<TelemetryValue>{std::uint64_t{43'981}});
    CHECK_SAME(value_of(decode(point(29'002, DmDataType::Int16), block)),
               std::optional<TelemetryValue>{std::int64_t{as_int16(0xABCD)}});
    CHECK_SAME(value_of(decode(wide(29'001, DmDataType::UInt32, WordOrder::HighWordFirst), block)),
               std::optional<TelemetryValue>{std::uint64_t{0x1234ABCD}});
}

// ---- Stable names
// ------------------------------------------------------------------------------------

FINS_TEST(DmDecoder, NamesAndDiagnosticsAreStable)
{
    CHECK_SAME(to_string(DmDataType::Bool), std::string_view{"bool"});
    CHECK_SAME(to_string(DmDataType::UInt16), std::string_view{"uint16"});
    CHECK_SAME(to_string(DmDataType::Int16), std::string_view{"int16"});
    CHECK_SAME(to_string(DmDataType::UInt32), std::string_view{"uint32"});
    CHECK_SAME(to_string(DmDataType::Int32), std::string_view{"int32"});
    CHECK_SAME(to_string(DmDataType::Float32), std::string_view{"float32"});
    CHECK_SAME(to_string(WordOrder::HighWordFirst), std::string_view{"high_word_first"});
    CHECK_SAME(to_string(WordOrder::LowWordFirst), std::string_view{"low_word_first"});
    CHECK_SAME(decode_diagnostic(DmDecodeError::NonFiniteValue),
               std::string{"decode_non_finite_value"});
    CHECK_SAME(decode_diagnostic(DmDecodeError::InvalidBit), std::string{"decode_invalid_bit"});
    CHECK_EQ(word_width(DmDataType::Bool), 1);
    CHECK_EQ(word_width(DmDataType::Float32), 2);
}

} // namespace

FINS_TEST_MAIN()
