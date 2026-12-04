#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/fins/dm_decoder.hpp"
#include "ieg/fins/fins_client.hpp"
#include "ieg/fins/fins_udp_client.hpp"
#include "ieg/fins/retry_policy.hpp"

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

// Omron FINS/UDP acquisition source (MVP 4 step 3): polls DM words of one PLC through an
// IFinsClient and reports them through the protocol-neutral IAcquisitionSource contract.
// Read-only: only Memory Area Read (01 01) of the DM word area (0x82) is ever sent.
namespace ieg::fins {

// One configured value. `locator` is the opaque key an acquisition::Item refers to (the runtime
// integration will use "<asset>/<tag>", as the Modbus source does).
struct FinsPointConfig
{
    std::string locator;
    DmPoint point;

    friend bool operator==(const FinsPointConfig&, const FinsPointConfig&) = default;
};

// One PLC. The runtime builds it from a "fins" YAML device (src/runtime/fins_source_factory.*).
struct FinsSourceConfig
{
    // Unique acquisition source ID, e.g. "line1-cj2h".
    std::string source_id;
    // Endpoint, FINS route, per-request timeout and DM limits (999 words, D0..D32767 by default).
    FinsUdpClientOptions client;
    std::chrono::milliseconds poll_interval{1000};
    std::vector<FinsPointConfig> points;
};

// Time source and interruptible wait of the worker; injectable so tests control time.
// (Same contract as modbus::ISourceClock; both may move to a shared header during the runtime
// integration.)
class IFinsSourceClock
{
public:
    using time_point = std::chrono::steady_clock::time_point;

    IFinsSourceClock() = default;
    virtual ~IFinsSourceClock() = default;
    IFinsSourceClock(const IFinsSourceClock&) = delete;
    IFinsSourceClock& operator=(const IFinsSourceClock&) = delete;
    IFinsSourceClock(IFinsSourceClock&&) = delete;
    IFinsSourceClock& operator=(IFinsSourceClock&&) = delete;

    [[nodiscard]] virtual time_point now() = 0;
    // Blocks until `deadline` or until `stop` is requested; returns false if stop was requested.
    virtual bool wait_until(time_point deadline, const std::stop_token& stop) = 0;
};

// std::chrono::steady_clock with a condition_variable_any wait that wakes on stop requests.
class SteadyFinsSourceClock final : public IFinsSourceClock
{
public:
    [[nodiscard]] time_point now() override;
    bool wait_until(time_point deadline, const std::stop_token& stop) override;
};

struct FinsSourceOptions
{
    // Immediate retries within a cycle and cross-cycle backoff (docs/MVP4_FINS_DESIGN.md §10).
    RetryPolicy retry;
    // Every backoff delay (not the regular poll interval) is multiplied by a uniformly random
    // factor in [1 - jitter, 1]; 0 = none.
    double backoff_jitter{0.2};
    // Seed of the jitter generator; nullopt seeds from std::random_device. Tests fix it.
    std::optional<std::uint64_t> jitter_seed;
    // Unconfigured DM words a read block may bridge between two points (0 = never read a word
    // that no point covers).
    std::uint16_t max_gap_words{0};
    // After this many consecutive cycles without any answer from the PLC (timeouts or send
    // failures; an end code or a malformed response is an answer), the client is closed and
    // reopened before every further cycle until the PLC answers again. Reopening resolves the
    // host name again and binds a new socket, so a PLC whose name now points to another address
    // (a replaced device, a recreated container) is found again. 0 = never reopen for this
    // reason. The default equals the retry policy's default failed_cycles_before_backoff.
    std::uint32_t reopen_after_unanswered_cycles{3};
};

// Creates the client; called on the worker thread, which also uses and destroys it.
using FinsClientFactory = std::function<std::unique_ptr<IFinsClient>()>;

// IAcquisitionSource for one Omron PLC over FINS/UDP.
//
// Items: each Item::locator names a configured point; a subset of the points may be requested.
// Updates carry quality Good with the decoded value, or Bad without value; source_timestamp is
// always empty (FINS DM reads carry no sample time). native_status is set only for a
// PLC-reported failure: the raw 16-bit FINS end code. Every other failure is described by
// Update::diagnostic: FINS errors use diagnostic(FinsError) ("timeout", "malformed_response",
// "fins_end_code_0x1234", ...), decoding failures decode_diagnostic() ("decode_...").
//
// Polling: the requested points are grouped into DM read blocks (contiguous or overlapping words,
// optionally bridging max_gap_words, at most limits.max_words_per_read words). A cycle reads every
// block once, strictly sequentially (one outstanding request). Cycles start on the fixed grid
// previous + poll_interval; overrun slots are skipped, never caught up.
//
// Errors (per block, after the retry policy's immediate retries):
//  - PLC-reported end code or malformed response: the block's points are Bad, the cycle continues
//    with the next block (the PLC did answer).
//  - Timeout or send failure: the block's and all remaining blocks' points are Bad (same
//    diagnostic) and the cycle ends: the PLC is not reachable now.
//  - Socket failure: like a timeout, and the client is closed and reopened before the next cycle.
//  - After reopen_after_unanswered_cycles consecutive cycles in which the PLC answered nothing,
//    the client is also reopened before every further cycle (new socket, host name resolved
//    again), until the PLC answers.
//  - Invalid request (cannot happen for validated points): the block's points are Bad.
// A cycle in which no block was read successfully is a failed cycle; consecutive failed cycles
// stretch the next poll by the policy's backoff (with jitter). A block is never split on an end
// code: this module does not interpret end codes.
//
// Status: Connecting when the client is (re)opened, also for the reopen after unanswered cycles;
// Connected when the PLC answers (success, end code or malformed response) for the first time
// after Connecting/Disconnected; Disconnected (with the error) when a cycle ends because the PLC
// or the socket failed, or the client cannot be created or opened. Only transitions are
// reported. A deliberate stop reports nothing.
//
// Threading and shutdown as ModbusTcpSource: one worker thread owns the client and invokes every
// callback, serialized. stop() ends waits at once; a request in progress completes first, so
// stop() can take up to one request timeout. Never call stop() from a callback.
class OmronFinsSource final : public acquisition::IAcquisitionSource
{
public:
    // Uses FinsUdpClient with config.client.
    explicit OmronFinsSource(const FinsSourceConfig& config, FinsSourceOptions options = {});
    // Throws std::invalid_argument listing every problem: empty source ID, no points, empty or
    // duplicate locators, invalid point options or DM range (against config.client.limits),
    // non-positive poll interval, client timeout longer than the poll interval, invalid client
    // options or retry policy, jitter outside [0, 1), missing factory or clock. No thread, no I/O.
    OmronFinsSource(
        FinsSourceConfig config, FinsClientFactory factory, FinsSourceOptions options = {},
        std::shared_ptr<IFinsSourceClock> clock = std::make_shared<SteadyFinsSourceClock>());
    ~OmronFinsSource() override;

    OmronFinsSource(const OmronFinsSource&) = delete;
    OmronFinsSource& operator=(const OmronFinsSource&) = delete;
    OmronFinsSource(OmronFinsSource&&) = delete;
    OmronFinsSource& operator=(OmronFinsSource&&) = delete;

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

    const FinsSourceConfig config_;
    const FinsClientFactory factory_;
    const FinsSourceOptions options_;
    const std::shared_ptr<IFinsSourceClock> clock_;

    std::mutex lifecycle_mutex_;
    Phase phase_{Phase::Idle};
    // Never reassigned: safe to use from any thread (stop() from a callback included).
    std::stop_source stop_source_;
    std::atomic<std::thread::id> worker_thread_; // set by the worker before its first callback
    std::unique_ptr<Worker> worker_;
    std::thread thread_; // joined by stop(), which the destructor calls
};

} // namespace ieg::fins
