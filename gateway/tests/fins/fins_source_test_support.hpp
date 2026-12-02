#pragma once

// Test doubles for OmronFinsSource: a manually stepped clock, a thread-safe fake PLC whose
// clients run on the source's worker thread, and a thread-safe callback recorder (the same
// design as the Modbus source test support).

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/fins/fins_client.hpp"
#include "ieg/fins/omron_fins_source.hpp"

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
#include <utility>
#include <vector>

namespace ieg::fins::testing {

// Virtual time: wait_until() blocks until the test advances the clock past the deadline (or stop
// is requested). Every deadline the worker waits for is recorded.
class ManualClock final : public IFinsSourceClock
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

// Thread-safe fake PLC with a DM memory. Scripted faults are consumed one per read (in order);
// `unreachable` makes every read time out; `failing_opens` makes the next opens fail.
class FakeFinsDevice
{
public:
    struct Request
    {
        std::uint16_t start{};
        std::size_t count{};

        friend bool operator==(const Request&, const Request&) = default;
    };

    FakeFinsDevice() : memory_(65'536, 0) {}

    void set_words(std::uint16_t start, const std::vector<std::uint16_t>& words)
    {
        const std::lock_guard lock(mutex_);
        std::ranges::copy(words, memory_.begin() + start);
    }

    void push_fault(FinsErrorKind kind, std::optional<std::uint16_t> end_code = std::nullopt)
    {
        const std::lock_guard lock(mutex_);
        faults_.push_back(FinsError{
            .kind = kind, .end_code = end_code, .system_errno = std::nullopt, .detail = "fake"});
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

    [[nodiscard]] int closes() const
    {
        const std::lock_guard lock(mutex_);
        return closes_;
    }

    [[nodiscard]] std::unique_ptr<IFinsClient> make_client();

private:
    friend class FakeDeviceClient;

    OpenResult open()
    {
        const std::lock_guard lock(mutex_);
        ++opens_;
        if (failing_opens_ > 0) {
            --failing_opens_;
            return OpenResult::failure(FinsError{.kind = FinsErrorKind::SocketError,
                                                 .end_code = std::nullopt,
                                                 .system_errno = std::nullopt,
                                                 .detail = "fake open failure"});
        }
        return OpenResult::success(std::monostate{});
    }

    void close() noexcept
    {
        const std::lock_guard lock(mutex_);
        ++closes_;
    }

    DmReadResult read(std::uint16_t start, std::span<std::uint16_t> out)
    {
        const std::lock_guard lock(mutex_);
        requests_.push_back(Request{.start = start, .count = out.size()});
        if (!faults_.empty()) {
            auto fault = std::move(faults_.front());
            faults_.pop_front();
            return DmReadResult::failure(std::move(fault));
        }
        if (unreachable_) {
            return DmReadResult::failure(FinsError{.kind = FinsErrorKind::Timeout,
                                                   .end_code = std::nullopt,
                                                   .system_errno = std::nullopt,
                                                   .detail = "fake unreachable"});
        }
        std::copy_n(memory_.begin() + start, out.size(), out.begin());
        return DmReadResult::success(DmReadInfo{.start = start,
                                                .count = static_cast<std::uint16_t>(out.size()),
                                                .sid = 1,
                                                .discarded_datagrams = 0});
    }

    mutable std::mutex mutex_;
    std::vector<std::uint16_t> memory_;
    std::deque<FinsError> faults_;
    std::vector<Request> requests_;
    bool unreachable_{false};
    int failing_opens_{0};
    int opens_{0};
    int closes_{0};
};

class FakeDeviceClient final : public IFinsClient
{
public:
    explicit FakeDeviceClient(FakeFinsDevice& device) : device_(device) {}
    ~FakeDeviceClient() override { close(); }

    FakeDeviceClient(const FakeDeviceClient&) = delete;
    FakeDeviceClient& operator=(const FakeDeviceClient&) = delete;
    FakeDeviceClient(FakeDeviceClient&&) = delete;
    FakeDeviceClient& operator=(FakeDeviceClient&&) = delete;

    [[nodiscard]] OpenResult open() override
    {
        auto result = device_.open();
        open_ = result.ok();
        return result;
    }

    [[nodiscard]] bool is_open() const noexcept override { return open_; }

    [[nodiscard]] DmReadResult read_dm_words(std::uint16_t start,
                                             std::span<std::uint16_t> out) override
    {
        if (!open_) {
            return DmReadResult::failure(FinsError{.kind = FinsErrorKind::NotOpen,
                                                   .end_code = std::nullopt,
                                                   .system_errno = std::nullopt,
                                                   .detail = "fake not open"});
        }
        return device_.read(start, out);
    }

    void close() noexcept override
    {
        if (open_) {
            open_ = false;
            device_.close();
        }
    }

private:
    FakeFinsDevice& device_;
    bool open_{false};
};

inline std::unique_ptr<IFinsClient> FakeFinsDevice::make_client()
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

} // namespace ieg::fins::testing
