#pragma once

#include "ieg/slmp/slmp_frame.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

// Transport-neutral, read-only SLMP client abstraction. This header must never expose socket or
// third-party types, so a fake can replace the real client in acquisition-source tests (the same
// pattern as ieg::modbus::IModbusClient and ieg::fins::IFinsClient).
namespace ieg::slmp {

enum class SlmpErrorKind : std::uint8_t
{
    // Rejected before any I/O (zero count, count above the limit, 24-bit address overflow,
    // outside the configured D area). Nothing was sent; the connection is unaffected.
    InvalidRequest,
    // A read was attempted while no connection is open (never opened, closed, or dropped after an
    // earlier failure).
    NotOpen,
    // open() failed: name resolution, socket creation, connection refused or connect timeout.
    ConnectFailed,
    // Sending the request failed at the OS level (for example a reset connection).
    SendFailed,
    // Waiting for or receiving the response failed at the OS level.
    ReceiveFailed,
    // The PLC closed the connection (orderly shutdown), before or in the middle of a response.
    ConnectionClosed,
    // The complete request could not be sent, or the complete response did not arrive, before
    // the deadline. The detail says how many response bytes had arrived.
    Timeout,
    // The bytes received are not a valid response to the request (subheader, routing echo,
    // length), or unsolicited bytes were pending before a request.
    MalformedResponse,
    // The PLC answered with a nonzero end code (kept raw in SlmpError::end_code).
    EndCode,
};

[[nodiscard]] std::string_view to_string(SlmpErrorKind kind) noexcept;

struct SlmpError
{
    SlmpErrorKind kind{SlmpErrorKind::MalformedResponse};
    // Raw SLMP end code; present only for EndCode. Never given an invented textual meaning: its
    // meaning depends on the PLC/module manual.
    std::optional<std::uint16_t> end_code;
    // Operating-system errno; present only when the failure came from the OS.
    std::optional<int> system_errno;
    // Human-readable detail for logs.
    std::string detail;
    // True once any byte of the request was written to the connection. False when the read
    // failed before sending: rejected request, not open, or a stale connection found while idle
    // (closed by the PLC, reset, or unsolicited bytes pending). A failure with nothing sent can be
    // repeated on a new connection without having asked the PLC twice.
    bool request_sent{false};

    friend bool operator==(const SlmpError&, const SlmpError&) = default;
};

// Stable symbolic diagnostic, e.g. "timeout", "connection_closed" or, for PLC-reported failures,
// "slmp_end_code_0xC051".
[[nodiscard]] std::string diagnostic(const SlmpError& error);

// Either a value or an SlmpError.
template <typename T>
class SlmpResult
{
public:
    [[nodiscard]] static SlmpResult success(T value)
    {
        return SlmpResult{std::variant<T, SlmpError>{std::in_place_index<0>, std::move(value)}};
    }
    [[nodiscard]] static SlmpResult failure(SlmpError error)
    {
        return SlmpResult{std::variant<T, SlmpError>{std::in_place_index<1>, std::move(error)}};
    }

    [[nodiscard]] bool ok() const noexcept { return state_.index() == 0; }

    // Precondition ok(); throws std::logic_error otherwise.
    [[nodiscard]] const T& value() const
    {
        if (const auto* value = std::get_if<0>(&state_)) {
            return *value;
        }
        throw std::logic_error("SlmpResult::value() called on a failed result");
    }

    // Precondition !ok(); throws std::logic_error otherwise.
    [[nodiscard]] const SlmpError& error() const
    {
        if (const auto* error = std::get_if<1>(&state_)) {
            return *error;
        }
        throw std::logic_error("SlmpResult::error() called on a successful result");
    }

private:
    explicit SlmpResult(std::variant<T, SlmpError> state) : state_(std::move(state)) {}

    std::variant<T, SlmpError> state_;
};

// Metadata of a successful D read; the words themselves are in the caller's buffer.
struct DReadInfo
{
    std::uint32_t start{};
    std::uint16_t count{};

    friend bool operator==(const DReadInfo&, const DReadInfo&) = default;
};

using OpenResult = SlmpResult<std::monostate>;
using DReadResult = SlmpResult<DReadInfo>;

// Blocking, read-only SLMP client for one PLC connection.
//
// Threading: not thread-safe. Exactly one owner thread calls every member function, including
// close() and the destructor. The client creates no threads.
//
// Requests: strictly one outstanding request. A request is never retried and a lost connection is
// never re-established by the client: retry, reconnect and backoff policy belong to the owner (the
// acquisition source). After a failure, is_open() tells whether the connection survived:
// InvalidRequest and EndCode leave it open; every transport or framing failure closes it.
class ISlmpClient
{
public:
    ISlmpClient() = default;
    virtual ~ISlmpClient() = default;
    ISlmpClient(const ISlmpClient&) = delete;
    ISlmpClient& operator=(const ISlmpClient&) = delete;
    ISlmpClient(ISlmpClient&&) = delete;
    ISlmpClient& operator=(ISlmpClient&&) = delete;

    // Establishes the connection (for TCP: resolve, connect within the connect timeout). Nothing
    // is sent. Re-opening closes first.
    [[nodiscard]] virtual OpenResult open() = 0;

    [[nodiscard]] virtual bool is_open() const noexcept = 0;

    // Reads out.size() consecutive D words starting at D`start` into `out` (Device Read 0401,
    // subcommand 0000, device code 0xA8). `out` is only written on success.
    [[nodiscard]] virtual DReadResult read_d_words(std::uint32_t start,
                                                   std::span<std::uint16_t> out) = 0;

    // Idempotent; safe before open().
    virtual void close() noexcept = 0;
};

} // namespace ieg::slmp
