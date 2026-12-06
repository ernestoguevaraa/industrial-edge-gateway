#pragma once

#include "ieg/fins/fins_frame.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

// Transport-neutral, read-only FINS client abstraction. This header must never expose socket or
// third-party types, so a fake can replace the real client in acquisition-source tests (the same
// pattern as ieg::modbus::IModbusClient).
namespace ieg::fins {

enum class FinsErrorKind : std::uint8_t
{
    // Rejected before any I/O (zero count, count above the limit, address overflow, outside the
    // configured DM area, output buffer size). Nothing was sent.
    InvalidRequest,
    // A read was attempted while the client is not open (never opened, or closed).
    NotOpen,
    // open() failed: name resolution, socket creation or local bind.
    SocketError,
    // The local UDP send failed (a successful send would still prove nothing about delivery).
    SendFailed,
    // Waiting for or receiving a datagram failed at the OS level.
    ReceiveFailed,
    // No acceptable response before the deadline. Discarded foreign datagrams are summarized in
    // the detail text.
    Timeout,
    // A datagram matching the request's route and SID was truncated or had the wrong length.
    MalformedResponse,
    // The PLC answered with a nonzero two-byte FINS end code (kept raw in FinsError::end_code).
    EndCode,
};

[[nodiscard]] std::string_view to_string(FinsErrorKind kind) noexcept;

struct FinsError
{
    FinsErrorKind kind{FinsErrorKind::MalformedResponse};
    // Raw FINS end code; present only for EndCode. Never given an invented textual meaning.
    std::optional<std::uint16_t> end_code;
    // Operating-system errno; present only when the failure came from the OS.
    std::optional<int> system_errno;
    // Human-readable detail for logs.
    std::string detail;

    friend bool operator==(const FinsError&, const FinsError&) = default;
};

// Stable symbolic diagnostic, e.g. "timeout", "malformed_response" or, for PLC-reported failures,
// "fins_end_code_0x1234" (docs/references/omron-fins/ERROR_CODES.md).
[[nodiscard]] std::string diagnostic(const FinsError& error);

// Either a value or a FinsError.
template <typename T>
class FinsResult
{
public:
    [[nodiscard]] static FinsResult success(T value)
    {
        return FinsResult{std::variant<T, FinsError>{std::in_place_index<0>, std::move(value)}};
    }
    [[nodiscard]] static FinsResult failure(FinsError error)
    {
        return FinsResult{std::variant<T, FinsError>{std::in_place_index<1>, std::move(error)}};
    }

    [[nodiscard]] bool ok() const noexcept { return state_.index() == 0; }

    // Precondition ok(); throws std::logic_error otherwise.
    [[nodiscard]] const T& value() const
    {
        if (const auto* value = std::get_if<0>(&state_)) {
            return *value;
        }
        throw std::logic_error("FinsResult::value() called on a failed result");
    }

    // Precondition !ok(); throws std::logic_error otherwise.
    [[nodiscard]] const FinsError& error() const
    {
        if (const auto* error = std::get_if<1>(&state_)) {
            return *error;
        }
        throw std::logic_error("FinsResult::error() called on a successful result");
    }

private:
    explicit FinsResult(std::variant<T, FinsError> state) : state_(std::move(state)) {}

    std::variant<T, FinsError> state_;
};

// Metadata of a successful DM read; the words themselves are in the caller's buffer.
struct DmReadInfo
{
    std::uint16_t start{};
    std::uint16_t count{};
    std::uint8_t sid{};
    // Foreign datagrams discarded while waiting for this response.
    std::uint32_t discarded_datagrams{};

    friend bool operator==(const DmReadInfo&, const DmReadInfo&) = default;
};

using OpenResult = FinsResult<std::monostate>;
using DmReadResult = FinsResult<DmReadInfo>;

// Blocking, read-only FINS client for one PLC route.
//
// Threading: not thread-safe. Exactly one owner thread calls every member function, including
// close() and the destructor. The client creates no threads.
//
// Requests: strictly one outstanding request. Each request uses a new SID. A request is never
// retried by the client: retry/backoff policy belongs to the owner (the acquisition source).
class IFinsClient
{
public:
    IFinsClient() = default;
    virtual ~IFinsClient() = default;
    IFinsClient(const IFinsClient&) = delete;
    IFinsClient& operator=(const IFinsClient&) = delete;
    IFinsClient(IFinsClient&&) = delete;
    IFinsClient& operator=(IFinsClient&&) = delete;

    // Prepares the transport (for UDP: resolve, create and bind the socket). No datagram is sent,
    // so success says nothing about the PLC's reachability. Re-opening closes first.
    [[nodiscard]] virtual OpenResult open() = 0;

    [[nodiscard]] virtual bool is_open() const noexcept = 0;

    // Reads out.size() consecutive DM words starting at D`start` into `out` (Memory Area Read
    // 01 01, area 0x82). `out` is only written on success.
    [[nodiscard]] virtual DmReadResult read_dm_words(std::uint16_t start,
                                                     std::span<std::uint16_t> out) = 0;

    // Idempotent; safe before open().
    virtual void close() noexcept = 0;
};

} // namespace ieg::fins
