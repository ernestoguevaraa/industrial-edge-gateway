#include "ieg/fins/dm_decoder.hpp"

#include <bit>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ieg::fins {
namespace {

static_assert(std::numeric_limits<float>::is_iec559, "float32 decoding requires IEEE 754 binary32");
static_assert(sizeof(float) == sizeof(std::uint32_t));

// Index of the point's first word in the block, or nullopt if any of its words lies outside.
std::optional<std::size_t> index_in_block(std::uint16_t address, const DmBlock& block,
                                          std::size_t width) noexcept
{
    if (address < block.start) {
        return std::nullopt;
    }
    const std::size_t index = std::size_t{address} - block.start;
    if (index + width > block.words.size()) {
        return std::nullopt;
    }
    return index;
}

std::uint32_t combine(std::uint16_t first, std::uint16_t second, WordOrder order) noexcept
{
    const auto high = order == WordOrder::HighWordFirst ? first : second;
    const auto low = order == WordOrder::HighWordFirst ? second : first;
    return (static_cast<std::uint32_t>(high) << 16U) | low;
}

// The unscaled value. `words` holds word_width(point.type) words; options are valid.
DmDecodeResult raw_value(const DmPoint& point, std::span<const std::uint16_t> words)
{
    const auto order = point.word_order.value_or(WordOrder::HighWordFirst);
    switch (point.type) {
    case DmDataType::Bool:
        return DmDecodeResult::success(
            ((static_cast<unsigned>(words[0]) >> point.bit.value_or(0)) & 1U) != 0U);
    case DmDataType::UInt16:
        return DmDecodeResult::success(std::uint64_t{words[0]});
    case DmDataType::Int16:
        return DmDecodeResult::success(std::int64_t{as_int16(words[0])});
    case DmDataType::UInt32:
        return DmDecodeResult::success(std::uint64_t{combine(words[0], words[1], order)});
    case DmDataType::Int32:
        return DmDecodeResult::success(
            std::int64_t{std::bit_cast<std::int32_t>(combine(words[0], words[1], order))});
    case DmDataType::Float32: {
        const auto value = std::bit_cast<float>(combine(words[0], words[1], order));
        if (!std::isfinite(value)) {
            return DmDecodeResult::failure(DmDecodeError::NonFiniteValue);
        }
        return DmDecodeResult::success(static_cast<double>(value));
    }
    }
    return DmDecodeResult::failure(DmDecodeError::InsufficientData); // invalid enum value
}

double as_double(const domain::TelemetryValue& value) noexcept
{
    if (const auto* unsigned_value = std::get_if<std::uint64_t>(&value)) {
        return static_cast<double>(*unsigned_value); // exact: at most 32 significant bits
    }
    if (const auto* signed_value = std::get_if<std::int64_t>(&value)) {
        return static_cast<double>(*signed_value); // exact: at most 32 significant bits
    }
    const auto* double_value = std::get_if<double>(&value);
    return double_value != nullptr ? *double_value : std::numeric_limits<double>::quiet_NaN();
}

} // namespace

std::string_view to_string(DmDataType type) noexcept
{
    switch (type) {
    case DmDataType::Bool:
        return "bool";
    case DmDataType::UInt16:
        return "uint16";
    case DmDataType::Int16:
        return "int16";
    case DmDataType::UInt32:
        return "uint32";
    case DmDataType::Int32:
        return "int32";
    case DmDataType::Float32:
        return "float32";
    }
    return "unknown";
}

std::string_view to_string(WordOrder order) noexcept
{
    switch (order) {
    case WordOrder::HighWordFirst:
        return "high_word_first";
    case WordOrder::LowWordFirst:
        return "low_word_first";
    }
    return "unknown";
}

std::string_view to_string(DmDecodeError error) noexcept
{
    switch (error) {
    case DmDecodeError::InsufficientData:
        return "insufficient_data";
    case DmDecodeError::InvalidWordOrder:
        return "invalid_word_order";
    case DmDecodeError::InvalidBit:
        return "invalid_bit";
    case DmDecodeError::InvalidScale:
        return "invalid_scale";
    case DmDecodeError::NonFiniteValue:
        return "non_finite_value";
    }
    return "unknown";
}

std::string decode_diagnostic(DmDecodeError error)
{
    return std::format("decode_{}", to_string(error));
}

std::optional<DmDecodeError> validate_point(const DmPoint& point) noexcept
{
    const bool wide = word_width(point.type) == 2;
    const bool is_bool = point.type == DmDataType::Bool;
    if (wide != point.word_order.has_value()) {
        return DmDecodeError::InvalidWordOrder;
    }
    if (is_bool != point.bit.has_value() || (point.bit && *point.bit > kMaxBitIndex)) {
        return DmDecodeError::InvalidBit;
    }
    if (point.scale && (is_bool || !std::isfinite(*point.scale) || *point.scale == 0.0)) {
        return DmDecodeError::InvalidScale;
    }
    return std::nullopt;
}

std::optional<RequestError> validate_point_range(const DmPoint& point,
                                                 const DmReadLimits& limits) noexcept
{
    return validate_dm_read(point.address, word_width(point.type), limits);
}

DmDecodeResult::DmDecodeResult(std::variant<domain::TelemetryValue, DmDecodeError> state)
    : state_(std::move(state))
{}

DmDecodeResult DmDecodeResult::success(domain::TelemetryValue value)
{
    return DmDecodeResult{std::variant<domain::TelemetryValue, DmDecodeError>{
        std::in_place_index<0>, std::move(value)}};
}

DmDecodeResult DmDecodeResult::failure(DmDecodeError error) noexcept
{
    return DmDecodeResult{
        std::variant<domain::TelemetryValue, DmDecodeError>{std::in_place_index<1>, error}};
}

bool DmDecodeResult::ok() const noexcept
{
    return state_.index() == 0;
}

const domain::TelemetryValue& DmDecodeResult::value() const
{
    if (const auto* value = std::get_if<0>(&state_)) {
        return *value;
    }
    throw std::logic_error("DmDecodeResult::value() called on a failed result");
}

DmDecodeError DmDecodeResult::error() const
{
    if (const auto* error = std::get_if<1>(&state_)) {
        return *error;
    }
    throw std::logic_error("DmDecodeResult::error() called on a successful result");
}

DmDecodeResult decode(const DmPoint& point, const DmBlock& block)
{
    if (const auto problem = validate_point(point)) {
        return DmDecodeResult::failure(*problem);
    }
    const std::size_t width = word_width(point.type);
    const auto index = index_in_block(point.address, block, width);
    if (!index) {
        return DmDecodeResult::failure(DmDecodeError::InsufficientData);
    }
    auto raw = raw_value(point, block.words.subspan(*index, width));
    if (!raw.ok() || !point.scale) {
        return raw;
    }
    const double scaled = as_double(raw.value()) * *point.scale;
    if (!std::isfinite(scaled)) {
        return DmDecodeResult::failure(DmDecodeError::NonFiniteValue);
    }
    return DmDecodeResult::success(scaled);
}

} // namespace ieg::fins
