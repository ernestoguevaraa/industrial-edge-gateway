#pragma once

#include "ieg/output/telemetry_publisher.hpp"

#include <gmock/gmock.h>

#include <string_view>

namespace ieg::output::testing {

class MockTelemetryPublisher : public ITelemetryPublisher
{
public:
    MOCK_METHOD(void, start, (PublisherStatusCallback on_status), (override));
    MOCK_METHOD(PublishResult, publish, (const domain::TelemetryPoint& point), (override));
    MOCK_METHOD(EncodeResult, encode, (const domain::TelemetryPoint& point), (const, override));
    MOCK_METHOD(PublishResult, publish_encoded,
                (std::string_view destination, std::string_view payload), (override));
    // gmock's generated body can throw on expectation failures; that only aborts a test run.
    // NOLINTNEXTLINE(bugprone-exception-escape)
    MOCK_METHOD(void, stop, (), (noexcept, override));
};

} // namespace ieg::output::testing
