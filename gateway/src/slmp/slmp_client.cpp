#include "ieg/slmp/slmp_client.hpp"

#include <format>

namespace ieg::slmp {

std::string_view to_string(SlmpErrorKind kind) noexcept
{
    switch (kind) {
    case SlmpErrorKind::InvalidRequest:
        return "invalid_request";
    case SlmpErrorKind::NotOpen:
        return "not_open";
    case SlmpErrorKind::ConnectFailed:
        return "connect_failed";
    case SlmpErrorKind::SendFailed:
        return "send_failed";
    case SlmpErrorKind::ReceiveFailed:
        return "receive_failed";
    case SlmpErrorKind::ConnectionClosed:
        return "connection_closed";
    case SlmpErrorKind::Timeout:
        return "timeout";
    case SlmpErrorKind::MalformedResponse:
        return "malformed_response";
    case SlmpErrorKind::EndCode:
        return "slmp_end_code";
    }
    return "unknown";
}

std::string diagnostic(const SlmpError& error)
{
    if (error.kind == SlmpErrorKind::EndCode && error.end_code) {
        return std::format("slmp_end_code_0x{:04X}", *error.end_code);
    }
    return std::string{to_string(error.kind)};
}

} // namespace ieg::slmp
