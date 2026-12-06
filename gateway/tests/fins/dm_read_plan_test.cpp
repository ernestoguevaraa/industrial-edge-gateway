// Read planning of the FINS source: grouping DM points into Memory Area Read blocks.

#include "fins/dm_read_plan.hpp"
#include "fins/fins_test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <vector>

namespace {

using namespace ieg::fins;
using detail::DmPlanLimits;
using detail::DmReadBlock;
using detail::PlannedDmPoint;

PlannedDmPoint word(std::uint16_t address, DmDataType type = DmDataType::UInt16)
{
    return PlannedDmPoint{.item = address,
                          .point =
                              DmPoint{.address = address,
                                      .type = type,
                                      .word_order = word_width(type) == 2
                                                        ? std::optional{WordOrder::HighWordFirst}
                                                        : std::nullopt,
                                      .bit = std::nullopt,
                                      .scale = std::nullopt}};
}

PlannedDmPoint bit(std::uint16_t address, std::uint8_t index)
{
    auto planned = word(address, DmDataType::Bool);
    planned.point.bit = index;
    return planned;
}

DmReadBlock block(std::uint16_t start, std::uint16_t count, std::vector<std::size_t> points)
{
    return DmReadBlock{.start = start, .count = count, .points = std::move(points)};
}

FINS_TEST(DmReadPlan, MergesContiguousPointsInAddressOrder)
{
    // Given out of order: D102 (float32, 2 words), D100, D101, D105.
    const std::vector<PlannedDmPoint> points{word(102, DmDataType::Float32), word(100), word(101),
                                             word(105)};
    CHECK_SAME(detail::plan_dm_reads(points, {}),
               (std::vector<DmReadBlock>{block(100, 4, {1, 2, 0}), block(105, 1, {3})}));
}

FINS_TEST(DmReadPlan, OverlappingPointsShareWords)
{
    // Several bits of D10, the word D10 itself and a 32-bit value starting at D10.
    const std::vector<PlannedDmPoint> points{bit(10, 0), bit(10, 15), word(10),
                                             word(10, DmDataType::Int32)};
    CHECK_SAME(detail::plan_dm_reads(points, {}),
               (std::vector<DmReadBlock>{block(10, 2, {0, 1, 2, 3})}));
}

FINS_TEST(DmReadPlan, GapsAreOnlyBridgedWhenAllowed)
{
    const std::vector<PlannedDmPoint> points{word(100), word(104), word(200)};
    CHECK_SAME(
        detail::plan_dm_reads(points, {}),
        (std::vector<DmReadBlock>{block(100, 1, {0}), block(104, 1, {1}), block(200, 1, {2})}));
    // Gap D101..D103 is 3 words.
    CHECK_SAME(
        detail::plan_dm_reads(points, DmPlanLimits{.max_words_per_read = 999, .max_gap_words = 2}),
        (std::vector<DmReadBlock>{block(100, 1, {0}), block(104, 1, {1}), block(200, 1, {2})}));
    CHECK_SAME(
        detail::plan_dm_reads(points, DmPlanLimits{.max_words_per_read = 999, .max_gap_words = 3}),
        (std::vector<DmReadBlock>{block(100, 5, {0, 1}), block(200, 1, {2})}));
    CHECK_SAME(
        detail::plan_dm_reads(points, DmPlanLimits{.max_words_per_read = 999, .max_gap_words = 95}),
        (std::vector<DmReadBlock>{block(100, 101, {0, 1, 2})}));
}

FINS_TEST(DmReadPlan, BlocksNeverExceedTheWordLimit)
{
    std::vector<PlannedDmPoint> points;
    for (std::uint16_t address = 0; address < 10; ++address) {
        points.push_back(word(address));
    }
    CHECK_SAME(
        detail::plan_dm_reads(points, DmPlanLimits{.max_words_per_read = 4, .max_gap_words = 0}),
        (std::vector<DmReadBlock>{block(0, 4, {0, 1, 2, 3}), block(4, 4, {4, 5, 6, 7}),
                                  block(8, 2, {8, 9})}));
    // A 32-bit point that would cross the limit starts a new block instead of being cut.
    const std::vector<PlannedDmPoint> wide{word(0), word(1), word(2, DmDataType::UInt32)};
    CHECK_SAME(
        detail::plan_dm_reads(wide, DmPlanLimits{.max_words_per_read = 3, .max_gap_words = 0}),
        (std::vector<DmReadBlock>{block(0, 2, {0, 1}), block(2, 2, {2})}));
}

FINS_TEST(DmReadPlan, HandlesTheEndOfTheAddressSpaceAndEmptyInput)
{
    CHECK(detail::plan_dm_reads({}, {}).empty());
    const std::vector<PlannedDmPoint> points{word(65'534, DmDataType::UInt32), word(65'533)};
    CHECK_SAME(detail::plan_dm_reads(points, {}),
               (std::vector<DmReadBlock>{block(65'533, 3, {1, 0})}));
}

FINS_TEST(DmReadPlan, PollGridSkipsOverrunSlots)
{
    using namespace std::chrono_literals;
    using TimePoint = std::chrono::steady_clock::time_point;
    const TimePoint zero{};
    CHECK_SAME(detail::next_poll_deadline(zero, zero + 10ms, 1000ms), zero + 1000ms);
    CHECK_SAME(detail::next_poll_deadline(zero, zero + 1000ms, 1000ms), zero + 1000ms);
    CHECK_SAME(detail::next_poll_deadline(zero, zero + 1001ms, 1000ms), zero + 2000ms);
    CHECK_SAME(detail::next_poll_deadline(zero, zero + 3500ms, 1000ms), zero + 4000ms);
}

} // namespace

FINS_TEST_MAIN()
