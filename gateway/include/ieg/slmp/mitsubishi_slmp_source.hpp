#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/slmp/register_decoder.hpp"
#include "ieg/slmp/retry_policy.hpp"
#include "ieg/slmp/slmp_client.hpp"
#include "ieg/slmp/slmp_tcp_client.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

// Mitsubishi SLMP acquisition source (MVP 5 step 2): polls D-register words of one PLC through an
// ISlmpClient (SLMP 3E binary over TCP) and reports them through the protocol-neutral
// IAcquisitionSource contract. Read-only: only Device Read (0401/0000) of D words is ever sent.
namespace ieg::slmp {

// One configured value. `locator` is the opaque key an acquisition::Item refers to (the runtime
// integration uses "<asset>/<tag>", as the Modbus and FINS sources do).
struct SlmpPointConfig
{
    std::string locator;
    RegisterPoint point;

    friend bool operator==(const SlmpPointConfig&, const SlmpPointConfig&) = default;
};

// One PLC connection.
struct SlmpSourceConfig
{
    // Unique acquisition source ID, e.g. "line2-fx5u".
    std::string source_id;
    // Endpoint (the port is required), routing, monitoring timer, timeouts and D limits
    // (960 words per read, D0..D7999 by default).
    SlmpTcpClientOptions client;
    std::chrono::milliseconds poll_interval{1000};
    std::vector<SlmpPointConfig> points;
};

// Time source and interruptible wait of the worker; injectable so tests control time. (Same
// contract as modbus::ISourceClock and fins::IFinsSourceClock; kept module-local so the SLMP
// module builds standalone.)
class ISlmpSourceClock
{
public:
    using time_point = std::chrono::steady_clock::time_point;

    ISlmpSourceClock() = default;
    virtual ~ISlmpSourceClock() = default;
    ISlmpSourceClock(const ISlmpSourceClock&) = delete;
    ISlmpSourceClock& operator=(const ISlmpSourceClock&) = delete;
    ISlmpSourceClock(ISlmpSourceClock&&) = delete;
    ISlmpSourceClock& operator=(ISlmpSourceClock&&) = delete;

    [[nodiscard]] virtual time_point now() = 0;
    // Blocks until `deadline` or until `stop` is requested; returns false if stop was requested.
    virtual bool wait_until(time_point deadline, const std::stop_token& stop) = 0;
};

// std::chrono::steady_clock with a condition_variable_any wait that wakes on stop requests.
class SteadySlmpSourceClock final : public ISlmpSourceClock
{
public:
    [[nodiscard]] time_point now() override;
    bool wait_until(time_point deadline, const std::stop_token& stop) override;
};

struct SlmpSourceOptions
{
    // Listed end-code repetitions, stale-connection reconnects and the cross-cycle (reconnect)
    // backoff (docs/MVP5_SLMP_DESIGN.md §10).
    RetryPolicy retry;
    // Every backoff delay (not the regular poll interval) is multiplied by a uniformly random
    // factor in [1 - jitter, 1]; 0 = none. Spreads reconnects of many gateways to one PLC.
    double backoff_jitter{0.2};
    // Seed of the jitter generator; nullopt seeds from std::random_device. Tests fix it.
    std::optional<std::uint64_t> jitter_seed;
    // Unconfigured D words a read block may bridge between two points (0 = never read a word that
    // no point covers).
    std::uint16_t max_gap_words{0};
};

// Creates the client; called on the worker thread, which also uses and destroys it.
using SlmpClientFactory = std::function<std::unique_ptr<ISlmpClient>()>;

// IAcquisitionSource for one Mitsubishi PLC over SLMP (3E binary, TCP).
//
// Items: each Item::locator names a configured point; a subset of the points may be requested.
// Updates carry quality Good with the decoded value, or Bad without value; source_timestamp is
// always empty (SLMP device reads carry no sample time). native_status is set only for a
// PLC-reported failure: the raw 16-bit SLMP end code. Every other failure is described by
// Update::diagnostic: SLMP errors use diagnostic(SlmpError) ("timeout", "connection_closed",
// "slmp_end_code_0xC051", ...), decoding failures decode_diagnostic() ("decode_...").
//
// Polling: the requested points are grouped into Device Read blocks (contiguous or overlapping
// words, optionally bridging max_gap_words, at most limits.max_words_per_read words). A cycle
// reads every block once, strictly sequentially on one TCP connection (one outstanding request).
// Cycles start on the fixed grid previous + poll_interval; overrun slots are skipped.
//
// Connection control (the client never reconnects by itself; this source decides):
//  - The connection is opened before the first cycle and kept open across cycles.
//  - A stale connection found before a request was sent (closed by the PLC while idle, reset,
//    unsolicited bytes) is reopened at once and the read repeated, once per read: an idle timeout
//    on the PLC side costs no data.
//  - Any other connection failure (timeout, malformed response, reset or close during a request,
//    failed reconnect): the block's and all remaining blocks' points are Bad with the same
//    diagnostic, the cycle ends, and the connection is reopened at the start of the next cycle.
//  - A PLC-reported end code keeps the connection: the block's points are Bad (native_status =
//    end code) and the cycle continues. Listed end codes are repeated first (RetryPolicy).
// A cycle in which no block was read successfully (including one whose connect failed) is a failed
// cycle; consecutive failed cycles stretch the next poll (and so the next reconnect) by the
// policy's backoff with jitter. A block is never split on an end code: end codes are not
// interpreted.
//
// Status (transitions only): Connecting before each (re)connect, with the reason as detail for an
// immediate stale-connection reconnect; Connected when the PLC first answers (data or end code)
// after Connecting/Disconnected, not merely when TCP connects; Disconnected "<diagnostic>:
// <detail>" when a connect fails or a cycle ends because of the connection, or "client_error: ..."
// when the client cannot be created. A deliberate stop reports nothing.
//
// Threading and shutdown as OmronFinsSource: one worker thread owns the client and invokes every
// callback, serialized. stop() ends waits at once; a request or connect in progress completes
// first, so stop() can take up to one request timeout plus one connect timeout. Never call stop()
// from a callback.
class MitsubishiSlmpSource final : public acquisition::IAcquisitionSource
{
public:
    // Uses SlmpTcpClient with config.client.
    explicit MitsubishiSlmpSource(const SlmpSourceConfig& config, SlmpSourceOptions options = {});
    // Throws std::invalid_argument listing every problem: empty source ID, no points, empty or
    // duplicate locators, invalid point options or D range (against config.client.limits),
    // non-positive poll interval, client timeout longer than the poll interval, invalid client
    // options or retry policy, jitter outside [0, 1), missing factory or clock. No thread, no I/O.
    MitsubishiSlmpSource(
        SlmpSourceConfig config, SlmpClientFactory factory, SlmpSourceOptions options = {},
        std::shared_ptr<ISlmpSourceClock> clock = std::make_shared<SteadySlmpSourceClock>());
    ~MitsubishiSlmpSource() override;

    MitsubishiSlmpSource(const MitsubishiSlmpSource&) = delete;
    MitsubishiSlmpSource& operator=(const MitsubishiSlmpSource&) = delete;
    MitsubishiSlmpSource(MitsubishiSlmpSource&&) = delete;
    MitsubishiSlmpSource& operator=(MitsubishiSlmpSource&&) = delete;

    [[nodiscard]] const std::string& id() const noexcept override;
    void start(std::vector<acquisition::Item> items, acquisition::Callbacks callbacks) override;
    void stop() noexcept override;

private:
    class Worker;

    enum class Phase : std::uint8_t
    {
        Idle,
        Started,
        Stopped
    };

    const SlmpSourceConfig config_;
    const SlmpClientFactory factory_;
    const SlmpSourceOptions options_;
    const std::shared_ptr<ISlmpSourceClock> clock_;

    std::mutex lifecycle_mutex_;
    Phase phase_{Phase::Idle};
    // Never reassigned: safe to use from any thread (stop() from a callback included).
    std::stop_source stop_source_;
    std::atomic<std::thread::id> worker_thread_; // set by the worker before its first callback
    std::unique_ptr<Worker> worker_;
    std::thread thread_; // joined by stop(), which the destructor calls
};

} // namespace ieg::slmp
