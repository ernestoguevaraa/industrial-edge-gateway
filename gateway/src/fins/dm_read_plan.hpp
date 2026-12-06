#pragma once

#include "ieg/acquisition/acquisition_source.hpp"
#include "ieg/fins/dm_decoder.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

// Read planning for OmronFinsSource: which DM Memory Area Reads one polling cycle sends. Private
// to the FINS source and its unit tests.
namespace ieg::fins::detail {

struct PlannedDmPoint
{
    acquisition::ItemId item{};
    DmPoint point;
};

// One Memory Area Read: `count` consecutive DM words starting at D`start`, covering the points
// with the given indices (into the PlannedDmPoint list), in address order.
struct DmReadBlock
{
    std::uint16_t start{};
    std::uint16_t count{};
    std::vector<std::size_t> points;

    friend bool operator==(const DmReadBlock&, const DmReadBlock&) = default;
};

struct DmPlanLimits
{
    // Words per request (1..kMaxDmWordsPerRead); every point fits because its width is <= 2.
    std::uint16_t max_words_per_read{kMaxDmWordsPerRead};
    // Unconfigured words one block may bridge between two points. 0 (default): a block never
    // contains a word that no point covers, like the Modbus planner.
    std::uint16_t max_gap_words{0};
};

// Coalesces points into as few reads as possible: points are taken in address order and merged
// into the current block while the gap to it is at most max_gap_words (overlapping points, e.g.
// several bits of one word, always merge) and the block stays within max_words_per_read.
// Precondition: every point passed validate_point_range() with at least 2 words per read.
[[nodiscard]] std::vector<DmReadBlock> plan_dm_reads(const std::vector<PlannedDmPoint>& points,
                                                     const DmPlanLimits& limits);

// Deadline of the next polling cycle on the fixed grid previous + k * interval (k >= 1): the
// first slot at or after `now`. Overrun slots are skipped (no catch-up burst) and the grid keeps
// its phase. Same rule as the Modbus source.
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

} // namespace ieg::fins::detail
