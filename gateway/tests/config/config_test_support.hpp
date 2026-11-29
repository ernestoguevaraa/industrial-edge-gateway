#pragma once

#include "ieg/config/config_loader.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

// Shared by the configuration tests (config_loader, modbus_config, persistence_config).
namespace ieg::config {

// The errors of a configuration that must be rejected; a test failure if it is accepted.
inline std::vector<std::string> errors_for(const std::string& yaml)
{
    try {
        (void)parse_config(yaml);
    } catch (const ConfigError& error) {
        return error.errors();
    }
    ADD_FAILURE() << "expected ConfigError for:\n" << yaml;
    return {};
}

} // namespace ieg::config
