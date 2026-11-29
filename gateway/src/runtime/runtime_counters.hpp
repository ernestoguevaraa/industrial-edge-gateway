#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ieg::runtime::detail {

// Counters written by the runtime's threads and read by stats() and the summary log. Relaxed
// atomics: each counter is independent, and a snapshot need not be consistent across counters.
struct RuntimeCounters
{
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> enqueued{0};
    std::atomic<std::uint64_t> queue_dropped{0};
    std::atomic<std::uint64_t> no_value{0};
    std::atomic<std::uint64_t> unknown_item{0};
    std::atomic<std::uint64_t> unknown_source{0};
    std::atomic<std::uint64_t> delivered{0};
    std::atomic<std::uint64_t> not_connected{0};
    std::atomic<std::uint64_t> unavailable{0};
    std::atomic<std::uint64_t> timeout{0};
    std::atomic<std::uint64_t> rejected{0};
    std::atomic<std::uint64_t> invalid_point{0};
    std::atomic<std::uint64_t> publish_errors{0};
    std::atomic<std::uint64_t> stopped_in_flight{0};
    std::atomic<std::uint64_t> shutdown_dropped{0};

    // Store-and-forward (consumer thread only writes). stored, store_evicted and store_rejected
    // mirror the store's own counters; backlog_* are a snapshot of its size.
    std::atomic<std::uint64_t> stored{0};
    std::atomic<std::uint64_t> replayed{0};
    std::atomic<std::uint64_t> store_evicted{0};
    std::atomic<std::uint64_t> store_rejected{0};
    std::atomic<std::uint64_t> store_errors{0};
    std::atomic<std::uint64_t> permanent_dropped{0};
    std::atomic<std::uint64_t> memory_only_dropped{0};
    std::atomic<std::size_t> backlog_messages{0};
    std::atomic<std::uint64_t> backlog_bytes{0};
};

[[nodiscard]] inline std::uint64_t load(const std::atomic<std::uint64_t>& counter) noexcept
{
    return counter.load(std::memory_order_relaxed);
}

inline void bump(std::atomic<std::uint64_t>& counter, std::uint64_t n = 1) noexcept
{
    counter.fetch_add(n, std::memory_order_relaxed);
}

} // namespace ieg::runtime::detail
