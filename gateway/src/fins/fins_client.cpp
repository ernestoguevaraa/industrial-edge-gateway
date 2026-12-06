#include "ieg/fins/fins_client.hpp"

#include <format>

namespace ieg::fins {

std::string_view to_string(FinsErrorKind kind) noexcept
{
    switch (kind) {
    case FinsErrorKind::InvalidRequest:
        return "invalid_request";
    case FinsErrorKind::NotOpen:
        return "not_open";
    case FinsErrorKind::SocketError:
        return "socket_error";
    case FinsErrorKind::SendFailed:
        return "send_failed";
    case FinsErrorKind::ReceiveFailed:
        return "receive_failed";
    case FinsErrorKind::Timeout:
        return "timeout";
    case FinsErrorKind::MalformedResponse:
        return "malformed_response";
    case FinsErrorKind::EndCode:
        return "fins_end_code";
    }
    return "unknown";
}

std::string diagnostic(const FinsError& error)
{
    if (error.kind == FinsErrorKind::EndCode && error.end_code) {
        return std::format("fins_end_code_0x{:04X}", *error.end_code);
    }
    return std::string{to_string(error.kind)};
}

} // namespace ieg::fins
