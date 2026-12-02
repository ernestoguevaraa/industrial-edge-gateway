#pragma once

#include "ieg/domain/telemetry.hpp"
#include "ieg/fins/fins_frame.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

// Transport-independent decoding of raw DM words (as returned by a FINS Memory Area Read) into
// TelemetryValue. Pure functions: no I/O, no global state, no third-party library.
//
// Conventions (docs/MVP4_FINS_DESIGN.md §9), identical to the Modbus decoder so that both
// protocols publish the same value types:
//  - uint16/int16 use the word at `address`; uint32/int32/float32 use `address` and
//    `address + 1`, combined by an explicit word order (never defaulted):
//    high_word_first -> (w[address] << 16) | w[address + 1]
//    low_word_first  -> (w[address + 1] << 16) | w[address]
//  - bool is one bit (0 = least significant .. 15) of the word at `address`.
//  - int16/int32 are two's complement; float32 is IEEE 754 binary32.
//  - Without scale: bool -> bool, uint16/uint32 -> std::uint64_t, int16/int32 -> std::int64_t,
//    float32 -> double. With scale: double(raw) * scale.
// What a DM word *means* (type, word order, scale) is a property of the PLC program; nothing here
// infers it.
namespace ieg::fins {

enum class DmDataType : std::uint8_t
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
[[nodiscard]] std::string_view to_string(DmDataType type) noexcept;
[[nodiscard]] std::string_view to_string(WordOrder order) noexcept;

// Number of consecutive DM words a value of `type` occupies (1 or 2).
[[nodiscard]] constexpr std::uint16_t word_width(DmDataType type) noexcept
{
    switch (type) {
    case DmDataType::UInt32:
    case DmDataType::Int32:
    case DmDataType::Float32:
        return 2;
    case DmDataType::Bool:
    case DmDataType::UInt16:
    case DmDataType::Int16:
        break;
    }
    return 1;
}

inline constexpr std::uint8_t kMaxBitIndex = 15;

// One value stored in DM words.
struct DmPoint
{
    std::uint16_t address{}; // D address of the (first) word
    DmDataType type{DmDataType::UInt16};
    // Required for 32-bit types, forbidden otherwise.
    std::optional<WordOrder> word_order;
    // Required for bool (0..15), forbidden otherwise.
    std::optional<std::uint8_t> bit;
    // Optional for numeric types (finite, nonzero), forbidden for bool.
    std::optional<double> scale;

    friend bool operator==(const DmPoint&, const DmPoint&) = default;
};

// Why a point could not be decoded. Every failure is reported; nothing is clamped or guessed.
enum class DmDecodeError : std::uint8_t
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

[[nodiscard]] std::string_view to_string(DmDecodeError error) noexcept;

// Diagnostic for a Bad update caused by decoding: "decode_" + to_string(error), the same form as
// the Modbus source uses (e.g. "decode_non_finite_value").
[[nodiscard]] std::string decode_diagnostic(DmDecodeError error);

// Checks the point's options (word order, bit, scale) without any data.
[[nodiscard]] std::optional<DmDecodeError> validate_point(const DmPoint& point) noexcept;

// Checks that every word of the point lies inside the readable DM range of `limits`
// (D0..D(dm_area_words - 1), 16-bit addresses, a 32-bit point fitting one read).
[[nodiscard]] std::optional<RequestError> validate_point_range(const DmPoint& point,
                                                               const DmReadLimits& limits) noexcept;

// Either a decoded value or the reason it could not be decoded.
class DmDecodeResult
{
public:
    [[nodiscard]] static DmDecodeResult success(domain::TelemetryValue value);
    [[nodiscard]] static DmDecodeResult failure(DmDecodeError error) noexcept;

    [[nodiscard]] bool ok() const noexcept;
    // Precondition ok(); throws std::logic_error otherwise.
    [[nodiscard]] const domain::TelemetryValue& value() const;
    // Precondition !ok(); throws std::logic_error otherwise.
    [[nodiscard]] DmDecodeError error() const;

    friend bool operator==(const DmDecodeResult&, const DmDecodeResult&) = default;

private:
    explicit DmDecodeResult(std::variant<domain::TelemetryValue, DmDecodeError> state);

    std::variant<domain::TelemetryValue, DmDecodeError> state_;
};

// Consecutive DM words read from the PLC: words[0] is D`start`.
struct DmBlock
{
    std::uint16_t start{};
    std::span<const std::uint16_t> words;
};

// Decodes `point` from `block`. Option problems are reported before data problems.
[[nodiscard]] DmDecodeResult decode(const DmPoint& point, const DmBlock& block);

} // namespace ieg::fins
