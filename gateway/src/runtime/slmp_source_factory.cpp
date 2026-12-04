#include "runtime/slmp_source_factory.hpp"

#include <limits>
#include <utility>

namespace ieg::runtime::detail {
namespace {

constexpr std::chrono::milliseconds kMonitoringTimerUnit{250};

slmp::DataType data_type(config::SlmpDataType type) noexcept
{
    switch (type) {
    case config::SlmpDataType::Bool:
        return slmp::DataType::Bool;
    case config::SlmpDataType::UInt16:
        return slmp::DataType::UInt16;
    case config::SlmpDataType::Int16:
        return slmp::DataType::Int16;
    case config::SlmpDataType::UInt32:
        return slmp::DataType::UInt32;
    case config::SlmpDataType::Int32:
        return slmp::DataType::Int32;
    case config::SlmpDataType::Float32:
        return slmp::DataType::Float32;
    }
    return slmp::DataType::UInt16;
}

std::optional<slmp::WordOrder> word_order(std::optional<config::SlmpWordOrder> order) noexcept
{
    if (!order) {
        return std::nullopt;
    }
    return *order == config::SlmpWordOrder::HighWordFirst ? slmp::WordOrder::HighWordFirst
                                                          : slmp::WordOrder::LowWordFirst;
}

// The wire value in 250 ms units. The loader accepts only multiples of 250 ms in 250..16383750;
// anything else (bypassing the loader) maps to 0, which the client rejects.
std::uint16_t monitoring_timer_units(std::chrono::milliseconds timer) noexcept
{
    if (timer.count() <= 0 || timer % kMonitoringTimerUnit != std::chrono::milliseconds::zero()) {
        return 0;
    }
    const auto units = timer / kMonitoringTimerUnit;
    return units > std::numeric_limits<std::uint16_t>::max() ? std::uint16_t{0}
                                                             : static_cast<std::uint16_t>(units);
}

} // namespace

std::string slmp_point_locator(const config::SlmpPointConfig& point)
{
    return point.asset + "/" + point.tag;
}

slmp::SlmpSourceConfig slmp_source_config_from(const config::SlmpDeviceConfig& device)
{
    slmp::SlmpTcpClientOptions client;
    client.host = device.host;
    client.port = device.port;
    client.route = slmp::SlmpRoute{.network = device.route.network,
                                   .station = device.route.station,
                                   .module_io = device.route.module_io,
                                   .multidrop = device.route.multidrop};
    client.monitoring_timer = monitoring_timer_units(device.monitoring_timer);
    client.connect_timeout = device.connect_timeout;
    client.timeout = device.timeout;
    client.limits = slmp::DReadLimits{.max_words_per_read = device.max_words_per_read,
                                      .d_area_words = device.d_area_words};

    slmp::SlmpSourceConfig source{.source_id = device.source_id,
                                  .client = std::move(client),
                                  .poll_interval = device.poll_interval,
                                  .points = {}};
    source.points.reserve(device.points.size());
    for (const auto& point : device.points) {
        source.points.push_back(slmp::SlmpPointConfig{
            .locator = slmp_point_locator(point),
            .point = slmp::RegisterPoint{.address = point.d_address,
                                         .type = data_type(point.type),
                                         .word_order = word_order(point.word_order),
                                         .bit = point.bit,
                                         .scale = point.scale}});
    }
    return source;
}

slmp::SlmpSourceOptions slmp_source_options_from(const config::SlmpDeviceConfig& device)
{
    slmp::SlmpSourceOptions options;
    options.retry.max_attempts = device.max_attempts;
    options.retry.retry_delay = device.retry_delay;
    options.retry.retryable_end_codes.reserve(device.retryable_end_codes.size());
    for (const auto code : device.retryable_end_codes) {
        options.retry.retryable_end_codes.push_back(
            slmp::EndCodeRule{.mask = 0xFFFF, .value = code});
    }
    options.max_gap_words = device.max_gap_words;
    return options;
}

std::unique_ptr<acquisition::IAcquisitionSource>
make_slmp_source(const config::SlmpDeviceConfig& device)
{
    return std::make_unique<slmp::MitsubishiSlmpSource>(slmp_source_config_from(device),
                                                        slmp_source_options_from(device));
}

} // namespace ieg::runtime::detail
