#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/config/gateway_config.hpp"
#include "ieg/fins/omron_fins_source.hpp"

#include <memory>
#include <string>

// Maps the validated "fins" configuration onto the configuration-independent FINS module
// (gateway_fins_source), which builds without the gateway's configuration library.
namespace ieg::runtime::detail {

// Item locator of a configured FINS point: "<asset>/<tag>", as for Modbus points. Unique within a
// device because (asset, tag) is unique across the configuration; neither may contain '/'.
[[nodiscard]] std::string fins_point_locator(const config::FinsPointConfig& point);

// Endpoint, route, timeout, DM limits and points (locators as fins_point_locator()).
[[nodiscard]] fins::FinsSourceConfig
fins_source_config_from(const config::FinsDeviceConfig& device);

// Immediate retries (max_attempts, retry_delay, exact retryable end codes) and max_gap_words;
// cross-cycle backoff and jitter keep the module defaults.
[[nodiscard]] fins::FinsSourceOptions
fins_source_options_from(const config::FinsDeviceConfig& device);

// An OmronFinsSource using FinsUdpClient. No thread, no network activity until start().
// Throws std::invalid_argument if the device configuration is invalid (the configuration loader
// rejects such configurations first).
[[nodiscard]] std::unique_ptr<acquisition::IAcquisitionSource>
make_fins_source(const config::FinsDeviceConfig& device);

} // namespace ieg::runtime::detail
