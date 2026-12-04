#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/slmp/register_decoder.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

// Read planning for MitsubishiSlmpSource: which Device Reads one polling cycle sends. Private to
// the SLMP source and its unit tests.
namespace ieg::slmp::detail {

struct PlannedPoint
{
    acquisition::ItemId item{};
    RegisterPoint point;
};

// One Device Read: `count` consecutive D words starting at D`start`, covering the points with the
// given indices (into the PlannedPoint list), in address order.
struct DReadBlock
{
    std::uint32_t start{};
    std::uint16_t count{};
    std::vector<std::size_t> points;

    friend bool operator==(const DReadBlock&, const DReadBlock&) = default;
};

struct PlanLimits
{
    // Words per request (1..kMaxWordsPerRead); every point fits because its width is <= 2.
    std::uint16_t max_words_per_read{kMaxWordsPerRead};
    // Unconfigured words one block may bridge between two points. 0 (default): a block never
    // contains a word that no point covers.
    std::uint16_t max_gap_words{0};
};

// Coalesces points into as few reads as possible: points are taken in address order and merged
// into the current block while the gap to it is at most max_gap_words (overlapping points, e.g.
// several bits of one word, always merge) and the block stays within max_words_per_read.
// Precondition: every point passed validate_point_range() (so a 32-bit point fits one read).
[[nodiscard]] std::vector<DReadBlock> plan_d_reads(const std::vector<PlannedPoint>& points,
                                                   const PlanLimits& limits);

// Deadline of the next polling cycle on the fixed grid previous + k * interval (k >= 1): the
// first slot at or after `now`. Overrun slots are skipped (no catch-up burst) and the grid keeps
// its phase. Same rule as the Modbus and FINS sources.
template <typename TimePoint, typename Duration>
[[nodiscard]] TimePoint next_poll_deadline(TimePoint previous, TimePoint now, Duration interval)
{
    auto next = previous + interval;
    if (next < now) {
        auto slots = (now - previous) / interval; // whole slots that already passed
        if (previous + (slots * interval) < now) {
            ++slots;
        }
        next = previous + (slots * interval);
    }
    return next;
}

} // namespace ieg::slmp::detail
