#pragma once

// Test doubles for the SLMP retry policy and MitsubishiSlmpSource: a manually stepped clock, a
// thread-safe fake PLC whose clients run on the source's worker thread, and a thread-safe callback
// recorder (the same design as the FINS and Modbus source test support).
//
// The fake client honours the ISlmpClient connection contract of SlmpTcpClient: InvalidRequest and
// EndCode keep the connection open; every other failure closes it (is_open() becomes false).

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/slmp/mitsubishi_slmp_source.hpp"
#include "ieg/slmp/slmp_client.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ieg::slmp::testing {

// Virtual time: wait_until() blocks until the test advances the clock past the deadline (or stop
// is requested). Every deadline the worker waits for is recorded.
class ManualClock final : public ISlmpSourceClock
{
public:
    [[nodiscard]] time_point now() override
    {
        const std::lock_guard lock(mutex_);
        return now_;
    }

    bool wait_until(time_point deadline, const std::stop_token& stop) override
    {
        // Registered before taking the lock: it may run immediately on this thread.
        const std::stop_callback wake(stop, [this] {
            const std::lock_guard lock(mutex_);
            changed_.notify_all();
        });
        std::unique_lock lock(mutex_);
        deadlines_.push_back(deadline);
        ++waiting_;
        changed_.notify_all();
        changed_.wait(lock, [&] { return now_ >= deadline || stop.stop_requested(); });
        --waiting_;
        return !stop.stop_requested();
    }

    // Advances to the latest recorded deadline (releases a waiting worker).
    void advance_to_deadline()
    {
        {
            const std::lock_guard lock(mutex_);
            if (!deadlines_.empty()) {
                now_ = std::max(now_, deadlines_.back());
            }
        }
        changed_.notify_all();
    }

    // Waits (in real time) until the worker has recorded `count` waits in total and is blocked.
    bool wait_for_waits(std::size_t count,
                        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000})
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout,
                                 [&] { return deadlines_.size() >= count && waiting_ > 0; });
    }

    // Every deadline waited for, in order (absolute; start() is the initial time).
    [[nodiscard]] std::vector<time_point> deadlines() const
    {
        const std::lock_guard lock(mutex_);
        return deadlines_;
    }

    [[nodiscard]] static time_point start() noexcept { return time_point{}; }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    time_point now_; // starts at the zero time point
    std::vector<time_point> deadlines_;
    int waiting_{0};
};

[[nodiscard]] inline SlmpError fake_error(SlmpErrorKind kind,
                                          std::optional<std::uint16_t> end_code = std::nullopt,
                                          bool request_sent = true)
{
    return SlmpError{.kind = kind,
                     .end_code = end_code,
                     .system_errno = std::nullopt,
                     .detail = "fake",
                     .request_sent = request_sent};
}

// Whether SlmpTcpClient closes its connection after a read failing with `kind`.
[[nodiscard]] constexpr bool closes_connection(SlmpErrorKind kind) noexcept
{
    return kind != SlmpErrorKind::InvalidRequest && kind != SlmpErrorKind::EndCode &&
           kind != SlmpErrorKind::NotOpen;
}

// Thread-safe fake PLC with a sparse D memory. Scripted faults are consumed one per read (in
// order); `unreachable` makes every read time out; `failing_opens` makes the next opens fail.
class FakeSlmpDevice
{
public:
    struct Request
    {
        std::uint32_t start{};
        std::size_t count{};

        friend bool operator==(const Request&, const Request&) = default;
    };

    void set_words(std::uint32_t start, const std::vector<std::uint16_t>& words)
    {
        const std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < words.size(); ++i) {
            memory_[start + static_cast<std::uint32_t>(i)] = words[i];
        }
    }

    void push_fault(SlmpError error)
    {
        const std::lock_guard lock(mutex_);
        faults_.push_back(std::move(error));
    }

    // The PLC closes the (idle) connection: the next read finds it closed before sending.
    void push_idle_close()
    {
        push_fault(fake_error(SlmpErrorKind::ConnectionClosed, std::nullopt, false));
    }

    void set_unreachable(bool unreachable)
    {
        const std::lock_guard lock(mutex_);
        unreachable_ = unreachable;
    }

    void fail_next_opens(int count)
    {
        const std::lock_guard lock(mutex_);
        failing_opens_ = count;
    }

    // Every read call that reached the device (scripted faults included).
    [[nodiscard]] std::vector<Request> requests() const
    {
        const std::lock_guard lock(mutex_);
        return requests_;
    }

    [[nodiscard]] int opens() const
    {
        const std::lock_guard lock(mutex_);
        return opens_;
    }

    // Explicit close() calls on an open client.
    [[nodiscard]] int closes() const
    {
        const std::lock_guard lock(mutex_);
        return closes_;
    }

    // Connections dropped by a failing read (as SlmpTcpClient does).
    [[nodiscard]] int drops() const
    {
        const std::lock_guard lock(mutex_);
        return drops_;
    }

    [[nodiscard]] std::unique_ptr<ISlmpClient> make_client();

private:
    friend class FakeDeviceClient;

    OpenResult open()
    {
        const std::lock_guard lock(mutex_);
        ++opens_;
        if (failing_opens_ > 0) {
            --failing_opens_;
            return OpenResult::failure(
                fake_error(SlmpErrorKind::ConnectFailed, std::nullopt, false));
        }
        return OpenResult::success(std::monostate{});
    }

    void closed(bool dropped) noexcept
    {
        const std::lock_guard lock(mutex_);
        ++(dropped ? drops_ : closes_);
    }

    DReadResult read(std::uint32_t start, std::span<std::uint16_t> out)
    {
        const std::lock_guard lock(mutex_);
        requests_.push_back(Request{.start = start, .count = out.size()});
        if (!faults_.empty()) {
            auto fault = std::move(faults_.front());
            faults_.pop_front();
            return DReadResult::failure(std::move(fault));
        }
        if (unreachable_) {
            return DReadResult::failure(fake_error(SlmpErrorKind::Timeout));
        }
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto found = memory_.find(start + static_cast<std::uint32_t>(i));
            out[i] = found == memory_.end() ? std::uint16_t{0} : found->second;
        }
        return DReadResult::success(
            DReadInfo{.start = start, .count = static_cast<std::uint16_t>(out.size())});
    }

    mutable std::mutex mutex_;
    std::unordered_map<std::uint32_t, std::uint16_t> memory_;
    std::deque<SlmpError> faults_;
    std::vector<Request> requests_;
    bool unreachable_{false};
    int failing_opens_{0};
    int opens_{0};
    int closes_{0};
    int drops_{0};
};

class FakeDeviceClient final : public ISlmpClient
{
public:
    explicit FakeDeviceClient(FakeSlmpDevice& device) : device_(device) {}
    ~FakeDeviceClient() override { close(); }

    FakeDeviceClient(const FakeDeviceClient&) = delete;
    FakeDeviceClient& operator=(const FakeDeviceClient&) = delete;
    FakeDeviceClient(FakeDeviceClient&&) = delete;
    FakeDeviceClient& operator=(FakeDeviceClient&&) = delete;

    [[nodiscard]] OpenResult open() override
    {
        close();
        auto result = device_.open();
        open_ = result.ok();
        return result;
    }

    [[nodiscard]] bool is_open() const noexcept override { return open_; }

    [[nodiscard]] DReadResult read_d_words(std::uint32_t start,
                                           std::span<std::uint16_t> out) override
    {
        if (!open_) {
            return DReadResult::failure(fake_error(SlmpErrorKind::NotOpen, std::nullopt, false));
        }
        auto result = device_.read(start, out);
        if (!result.ok() && closes_connection(result.error().kind)) {
            open_ = false;
            device_.closed(true);
        }
        return result;
    }

    void close() noexcept override
    {
        if (open_) {
            open_ = false;
            device_.closed(false);
        }
    }

private:
    FakeSlmpDevice& device_;
    bool open_{false};
};

inline std::unique_ptr<ISlmpClient> FakeSlmpDevice::make_client()
{
    return std::make_unique<FakeDeviceClient>(*this);
}

// Thread-safe sink for acquisition callbacks.
class SourceRecorder
{
public:
    acquisition::Callbacks callbacks()
    {
        return acquisition::Callbacks{
            .on_update = [this](const acquisition::Update& u) { record(updates_, u); },
            .on_status = [this](const acquisition::Status& s) { record(statuses_, s); }};
    }

    bool wait_for_updates(std::size_t count,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds{5000})
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return updates_.size() >= count; });
    }

    [[nodiscard]] std::vector<acquisition::Update> updates() const
    {
        const std::lock_guard lock(mutex_);
        return updates_;
    }

    [[nodiscard]] std::vector<acquisition::ConnectionState> states() const
    {
        const std::lock_guard lock(mutex_);
        std::vector<acquisition::ConnectionState> states;
        states.reserve(statuses_.size());
        for (const auto& status : statuses_) {
            states.push_back(status.state);
        }
        return states;
    }

    [[nodiscard]] std::vector<acquisition::Status> statuses() const
    {
        const std::lock_guard lock(mutex_);
        return statuses_;
    }

private:
    template <typename T>
    void record(std::vector<T>& into, const T& value)
    {
        {
            const std::lock_guard lock(mutex_);
            into.push_back(value);
        }
        changed_.notify_all();
    }

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<acquisition::Update> updates_;
    std::vector<acquisition::Status> statuses_;
};

} // namespace ieg::slmp::testing
