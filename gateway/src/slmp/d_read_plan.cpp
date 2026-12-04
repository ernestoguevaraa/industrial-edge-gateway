#include "slmp/d_read_plan.hpp"

#include <algorithm>
#include <numeric>

namespace ieg::slmp::detail {
namespace {

// One past the last word the point covers (computed in 64 bits; addresses are 24-bit).
std::uint64_t end_address(const RegisterPoint& point) noexcept
{
    return std::uint64_t{point.address} + word_width(point.type);
}

DReadBlock block_for(std::size_t index, const RegisterPoint& point)
{
    return DReadBlock{.start = point.address, .count = word_width(point.type), .points = {index}};
}

} // namespace

std::vector<DReadBlock> plan_d_reads(const std::vector<PlannedPoint>& points,
                                     const PlanLimits& limits)
{
    std::vector<std::size_t> order(points.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::stable_sort(order, [&points](std::size_t lhs, std::size_t rhs) {
        return points[lhs].point.address < points[rhs].point.address;
    });

    std::vector<DReadBlock> blocks;
    for (const std::size_t index : order) {
        const auto& point = points[index].point;
        if (!blocks.empty()) {
            auto& block = blocks.back();
            const std::uint64_t block_end = std::uint64_t{block.start} + block.count;
            const std::uint64_t new_end = std::max(block_end, end_address(point));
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

} // namespace ieg::slmp::detail
