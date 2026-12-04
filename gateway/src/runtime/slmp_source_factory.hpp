#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/config/gateway_config.hpp"
#include "ieg/slmp/mitsubishi_slmp_source.hpp"

#include <memory>
#include <string>

// Maps the validated "slmp" configuration onto the configuration-independent SLMP module
// (gateway_slmp_source), which builds without the gateway's configuration library.
namespace ieg::runtime::detail {

// Item locator of a configured SLMP point: "<asset>/<tag>", as for Modbus and FINS points.
// Unique within a device because (asset, tag) is unique across the configuration; neither may
// contain '/'.
[[nodiscard]] std::string slmp_point_locator(const config::SlmpPointConfig& point);

// Endpoint, route, monitoring timer (ms -> 250 ms units), timeouts, D limits and points
// (locators as slmp_point_locator()).
[[nodiscard]] slmp::SlmpSourceConfig
slmp_source_config_from(const config::SlmpDeviceConfig& device);

// Listed end-code repetitions (max_attempts, retry_delay, exact retryable end codes) and
// max_gap_words; the stale-connection reconnect, cross-cycle backoff and jitter keep the module
// defaults.
[[nodiscard]] slmp::SlmpSourceOptions
slmp_source_options_from(const config::SlmpDeviceConfig& device);

// A MitsubishiSlmpSource using SlmpTcpClient. No thread, no network activity until start().
// Throws std::invalid_argument if the device configuration is invalid (the configuration loader
// rejects such configurations first).
[[nodiscard]] std::unique_ptr<acquisition::IAcquisitionSource>
make_slmp_source(const config::SlmpDeviceConfig& device);

} // namespace ieg::runtime::detail
