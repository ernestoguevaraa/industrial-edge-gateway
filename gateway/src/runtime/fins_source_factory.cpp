#include "runtime/fins_source_factory.hpp"

#include <utility>

namespace ieg::runtime::detail {
namespace {

fins::DmDataType dm_type(config::FinsDataType type) noexcept
{
    switch (type) {
    case config::FinsDataType::Bool:
        return fins::DmDataType::Bool;
    case config::FinsDataType::UInt16:
        return fins::DmDataType::UInt16;
    case config::FinsDataType::Int16:
        return fins::DmDataType::Int16;
    case config::FinsDataType::UInt32:
        return fins::DmDataType::UInt32;
    case config::FinsDataType::Int32:
        return fins::DmDataType::Int32;
    case config::FinsDataType::Float32:
        return fins::DmDataType::Float32;
    }
    return fins::DmDataType::UInt16;
}

std::optional<fins::WordOrder> word_order(std::optional<config::FinsWordOrder> order) noexcept
{
    if (!order) {
        return std::nullopt;
    }
    return *order == config::FinsWordOrder::HighWordFirst ? fins::WordOrder::HighWordFirst
                                                          : fins::WordOrder::LowWordFirst;
}

fins::FinsAddress address(const config::FinsNodeAddress& node) noexcept
{
    return fins::FinsAddress{.network = node.network, .node = node.node, .unit = node.unit};
}

} // namespace

std::string fins_point_locator(const config::FinsPointConfig& point)
{
    return point.asset + "/" + point.tag;
}

fins::FinsSourceConfig fins_source_config_from(const config::FinsDeviceConfig& device)
{
    fins::FinsSourceConfig source{
        .source_id = device.source_id,
        .client =
            fins::FinsUdpClientOptions{.host = device.host,
                                       .port = device.port,
                                       .local_port = device.local_port,
                                       .route = {.plc = address(device.plc),
                                                 .gateway = address(device.gateway),
                                                 .gateway_count = 0x02},
                                       .timeout = device.timeout,
                                       .limits = {.max_words_per_read = device.max_words_per_read,
                                                  .dm_area_words = device.dm_area_words},
                                       .first_sid = 0x01},
        .poll_interval = device.poll_interval,
        .points = {}};
    source.points.reserve(device.points.size());
    for (const auto& point : device.points) {
        source.points.push_back(
            fins::FinsPointConfig{.locator = fins_point_locator(point),
                                  .point = fins::DmPoint{.address = point.dm_address,
                                                         .type = dm_type(point.type),
                                                         .word_order = word_order(point.word_order),
                                                         .bit = point.bit,
                                                         .scale = point.scale}});
    }
    return source;
}

fins::FinsSourceOptions fins_source_options_from(const config::FinsDeviceConfig& device)
{
    fins::FinsSourceOptions options;
    options.retry.max_attempts = device.max_attempts;
    options.retry.retry_delay = device.retry_delay;
    options.retry.retryable_end_codes.reserve(device.retryable_end_codes.size());
    for (const auto code : device.retryable_end_codes) {
        options.retry.retryable_end_codes.push_back(
            fins::EndCodeRule{.mask = 0xFFFF, .value = code});
    }
    options.max_gap_words = device.max_gap_words;
    return options;
}

std::unique_ptr<acquisition::IAcquisitionSource>
make_fins_source(const config::FinsDeviceConfig& device)
{
    return std::make_unique<fins::OmronFinsSource>(fins_source_config_from(device),
                                                   fins_source_options_from(device));
}

} // namespace ieg::runtime::detail
