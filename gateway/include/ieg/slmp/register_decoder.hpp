#pragma once

#include "ieg/domain/telemetry.hpp"
#include "ieg/slmp/slmp_frame.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

// Transport-independent decoding of raw D-register words (as returned by an SLMP Device Read)
// into TelemetryValue. Pure functions: no I/O, no global state, no third-party library.
//
// Conventions (docs/MVP5_SLMP_DESIGN.md §9), identical to the Modbus and FINS decoders so that
// every protocol publishes the same value types and the configuration uses one vocabulary:
//  - uint16/int16 use the word at `address`; uint32/int32/float32 use `address` and
//    `address + 1`, combined by an explicit word order (never defaulted):
//    high_word_first -> (D[address] << 16) | D[address + 1]
//    low_word_first  -> (D[address + 1] << 16) | D[address]
//    (MELSEC instructions such as DMOV store the low word at the lower address, i.e.
//    low_word_first, but the order is a property of each PLC program and must be configured.)
//  - bool is one bit (0 = least significant .. 15) of the word at `address`.
//  - int16/int32 are two's complement; float32 is IEEE 754 binary32.
//  - Without scale: bool -> bool, uint16/uint32 -> std::uint64_t, int16/int32 -> std::int64_t,
//    float32 -> double. With scale: double(raw) * scale.
// Byte order inside a word is not a configuration option: SLMP binary transfers each word
// little-endian and the codec already returns it as a 16-bit value.
namespace ieg::slmp {

enum class DataType : std::uint8_t
{
    Bool,
    UInt16,
    Int16,
    UInt32,
    Int32,
    Float32,
};

enum class WordOrder : std::uint8_t
{
    HighWordFirst,
    LowWordFirst,
};

// Stable configuration names: "bool", "uint16", ..., "high_word_first", "low_word_first".
[[nodiscard]] std::string_view to_string(DataType type) noexcept;
[[nodiscard]] std::string_view to_string(WordOrder order) noexcept;

// Number of consecutive D words a value of `type` occupies (1 or 2).
[[nodiscard]] constexpr std::uint16_t word_width(DataType type) noexcept
{
    switch (type) {
    case DataType::UInt32:
    case DataType::Int32:
    case DataType::Float32:
        return 2;
    case DataType::Bool:
    case DataType::UInt16:
    case DataType::Int16:
        break;
    }
    return 1;
}

inline constexpr std::uint8_t kMaxBitIndex = 15;

// One value stored in D registers.
struct RegisterPoint
{
    std::uint32_t address{}; // D number of the (first) word, 0..0xFFFFFF
    DataType type{DataType::UInt16};
    // Required for 32-bit types, forbidden otherwise.
    std::optional<WordOrder> word_order;
    // Required for bool (0..15), forbidden otherwise.
    std::optional<std::uint8_t> bit;
    // Optional for numeric types (finite, nonzero), forbidden for bool.
    std::optional<double> scale;

    friend bool operator==(const RegisterPoint&, const RegisterPoint&) = default;
};

// Why a point could not be decoded. Every failure is reported; nothing is clamped or guessed.
enum class DecodeError : std::uint8_t
{
    // The block does not contain every word the point needs.
    InsufficientData,
    // word_order missing for a 32-bit type, or present for a 16-bit or bool type.
    InvalidWordOrder,
    // bit missing or above 15 for bool, or present for a numeric type.
    InvalidBit,
    // scale zero or not finite, or present for bool.
    InvalidScale,
    // float32 NaN or infinity, or a scaled result that is not finite.
    NonFiniteValue,
};

[[nodiscard]] std::string_view to_string(DecodeError error) noexcept;

// Diagnostic for a Bad update caused by decoding: "decode_" + to_string(error), the same form as
// the Modbus and FINS sources use (e.g. "decode_non_finite_value").
[[nodiscard]] std::string decode_diagnostic(DecodeError error);

// Checks the point's options (word order, bit, scale) without any data.
[[nodiscard]] std::optional<DecodeError> validate_point(const RegisterPoint& point) noexcept;

// Checks that every word of the point lies inside the readable D range of `limits`
// (D0..D(d_area_words - 1), 24-bit device numbers, a 32-bit point fitting one read).
[[nodiscard]] std::optional<RequestError> validate_point_range(const RegisterPoint& point,
                                                               const DReadLimits& limits) noexcept;

// Either a decoded value or the reason it could not be decoded.
class DecodeResult
{
public:
    [[nodiscard]] static DecodeResult success(domain::TelemetryValue value);
    [[nodiscard]] static DecodeResult failure(DecodeError error) noexcept;

    [[nodiscard]] bool ok() const noexcept;
    // Precondition ok(); throws std::logic_error otherwise.
    [[nodiscard]] const domain::TelemetryValue& value() const;
    // Precondition !ok(); throws std::logic_error otherwise.
    [[nodiscard]] DecodeError error() const;

    friend bool operator==(const DecodeResult&, const DecodeResult&) = default;

private:
    explicit DecodeResult(std::variant<domain::TelemetryValue, DecodeError> state);

    std::variant<domain::TelemetryValue, DecodeError> state_;
};

// Consecutive D words read from the PLC: words[0] is D`start`.
struct RegisterBlock
{
    std::uint32_t start{};
    std::span<const std::uint16_t> words;
};

// Decodes `point` from `block`. Option problems are reported before data problems.
[[nodiscard]] DecodeResult decode(const RegisterPoint& point, const RegisterBlock& block);

} // namespace ieg::slmp
