// Read planning of MitsubishiSlmpSource: grouping into Device Read blocks and the poll grid.
#include "slmp/d_read_plan.hpp"
#include "slmp/slmp_test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace {

using namespace ieg::slmp;
using namespace ieg::slmp::detail;
using namespace std::chrono_literals;

PlannedPoint at(std::uint32_t address, DataType type = DataType::UInt16,
                ieg::acquisition::ItemId item = 0)
{
    return PlannedPoint{
        .item = item,
        .point = RegisterPoint{
            .address = address,
            .type = type,
            .word_order =
                word_width(type) == 2 ? std::optional{WordOrder::LowWordFirst} : std::nullopt,
            .bit = type == DataType::Bool ? std::optional<std::uint8_t>{0} : std::nullopt,
            .scale = std::nullopt}};
}

SLMP_TEST(SlmpReadPlan, MergesContiguousPointsInAddressOrder)
{
    // Configured out of order: D12, D10, D11 (32-bit D11..D12 overlaps D12), D20.
    const std::vector<PlannedPoint> points{at(12), at(10), at(11, DataType::Int32), at(20)};
    const auto blocks = plan_d_reads(points, {});
    REQUIRE(blocks.size() == 2);
    CHECK_SAME(blocks[0], (DReadBlock{.start = 10, .count = 3, .points = {1, 2, 0}}));
    CHECK_SAME(blocks[1], (DReadBlock{.start = 20, .count = 1, .points = {3}}));
}

SLMP_TEST(SlmpReadPlan, OverlappingPointsShareWords)
{
    // Three bits of D5 and a uint16 view of the same word: one 1-word read.
    const std::vector<PlannedPoint> points{at(5, DataType::Bool), at(5, DataType::Bool),
                                           at(5, DataType::UInt16), at(5, DataType::Bool)};
    const auto blocks = plan_d_reads(points, {});
    REQUIRE(blocks.size() == 1);
    CHECK_EQ(blocks[0].count, 1);
    CHECK_EQ(blocks[0].points.size(), 4U);
}

SLMP_TEST(SlmpReadPlan, GapsAreBridgedOnlyUpToTheLimit)
{
    const std::vector<PlannedPoint> points{at(0), at(3), at(10)};
    // Default: no unconfigured word is ever read.
    CHECK_EQ(plan_d_reads(points, {}).size(), 3U);
    // Gap of 2 words (D1, D2) bridged, gap of 6 (D4..D9) not.
    const auto bridged = plan_d_reads(points, {.max_words_per_read = 960, .max_gap_words = 2});
    REQUIRE(bridged.size() == 2);
    CHECK_SAME(bridged[0], (DReadBlock{.start = 0, .count = 4, .points = {0, 1}}));
    CHECK_EQ(plan_d_reads(points, {.max_words_per_read = 960, .max_gap_words = 6}).size(), 1U);
    // Boundary: a gap of exactly max_gap_words is bridged, one more word is not.
    const std::vector<PlannedPoint> two{at(0), at(3)};
    CHECK_EQ(plan_d_reads(two, {.max_words_per_read = 960, .max_gap_words = 2}).size(), 1U);
    CHECK_EQ(plan_d_reads(two, {.max_words_per_read = 960, .max_gap_words = 1}).size(), 2U);
}

SLMP_TEST(SlmpReadPlan, WordLimitSplitsBlocksWithoutCuttingAPoint)
{
    const std::vector<PlannedPoint> points{at(0), at(1), at(2, DataType::Float32), at(4)};
    const auto blocks = plan_d_reads(points, {.max_words_per_read = 3, .max_gap_words = 0});
    REQUIRE(blocks.size() == 2);
    CHECK_SAME(blocks[0], (DReadBlock{.start = 0, .count = 2, .points = {0, 1}}));
    CHECK_SAME(blocks[1], (DReadBlock{.start = 2, .count = 3, .points = {2, 3}}));

    // 960 contiguous words fit one read, 961 need two.
    std::vector<PlannedPoint> many;
    for (std::uint32_t address = 0; address < 961; ++address) {
        many.push_back(at(address));
    }
    const auto split = plan_d_reads(many, {});
    REQUIRE(split.size() == 2);
    CHECK_EQ(split[0].count, 960);
    CHECK_EQ(split[1].start, 960U);
    CHECK_EQ(split[1].count, 1);
}

SLMP_TEST(SlmpReadPlan, HandlesTwentyFourBitAddresses)
{
    const std::vector<PlannedPoint> points{at(0xFF'FFFE, DataType::UInt32), at(0x1'0000),
                                           at(0xFFFF)};
    const auto blocks = plan_d_reads(points, {});
    REQUIRE(blocks.size() == 2);
    CHECK_SAME(blocks[0], (DReadBlock{.start = 0xFFFF, .count = 2, .points = {2, 1}}));
    CHECK_SAME(blocks[1], (DReadBlock{.start = 0xFF'FFFE, .count = 2, .points = {0}}));
}

SLMP_TEST(SlmpReadPlan, PollGridSkipsOverrunSlots)
{
    using TimePoint = std::chrono::steady_clock::time_point;
    const TimePoint start{};
    CHECK_SAME(next_poll_deadline(start, start + 10ms, 1000ms), start + 1000ms);
    CHECK_SAME(next_poll_deadline(start, start + 1000ms, 1000ms), start + 1000ms);
    CHECK_SAME(next_poll_deadline(start, start + 1001ms, 1000ms), start + 2000ms);
    CHECK_SAME(next_poll_deadline(start, start + 3500ms, 1000ms), start + 4000ms);
}

} // namespace

SLMP_TEST_MAIN()
