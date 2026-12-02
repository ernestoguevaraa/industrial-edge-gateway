#include "fins/dm_read_plan.hpp"

#include <algorithm>
#include <numeric>

namespace ieg::fins::detail {
namespace {

// One past the last word the point covers (fits 32 bits: address <= 65535, width <= 2).
std::uint32_t end_address(const DmPoint& point) noexcept
{
    return std::uint32_t{point.address} + word_width(point.type);
}

DmReadBlock block_for(std::size_t index, const DmPoint& point)
{
    return DmReadBlock{.start = point.address, .count = word_width(point.type), .points = {index}};
}

} // namespace

std::vector<DmReadBlock> plan_dm_reads(const std::vector<PlannedDmPoint>& points,
                                       const DmPlanLimits& limits)
{
    std::vector<std::size_t> order(points.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::stable_sort(order, [&points](std::size_t lhs, std::size_t rhs) {
        return points[lhs].point.address < points[rhs].point.address;
    });

    std::vector<DmReadBlock> blocks;
    for (const std::size_t index : order) {
        const auto& point = points[index].point;
        if (!blocks.empty()) {
            auto& block = blocks.back();
            const std::uint32_t block_end = std::uint32_t{block.start} + block.count;
            const std::uint32_t new_end = std::max(block_end, end_address(point));
            const bool close_enough = point.address <= block_end + limits.max_gap_words;
            if (close_enough && new_end - block.start <= limits.max_words_per_read) {
                block.count = static_cast<std::uint16_t>(new_end - block.start);
                block.points.push_back(index);
                continue;
            }
        }
        blocks.push_back(block_for(index, point));
    }
    return blocks;
}

} // namespace ieg::fins::detail
