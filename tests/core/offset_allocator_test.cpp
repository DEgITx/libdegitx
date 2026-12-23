#include <degitx/core/offset_allocator.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/random.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace degitx {
namespace {

using test::CountingResource;

TEST(OffsetAllocatorTest, HandsOutNeighbouringRanges) {
    OffsetAllocator ranges(100);
    EXPECT_EQ(ranges.allocate(40), 0U);
    EXPECT_EQ(ranges.allocate(40), 40U);
    EXPECT_EQ(ranges.used(), 80U);
    EXPECT_EQ(ranges.allocate(30), std::nullopt);
    EXPECT_EQ(ranges.allocate(20), 80U);
    EXPECT_EQ(ranges.allocate(1), std::nullopt);
    EXPECT_EQ(ranges.largest_free(), 0U);
    ranges.reset(50);
    EXPECT_EQ(ranges.capacity(), 50U);
    EXPECT_EQ(ranges.used(), 0U);
    EXPECT_EQ(ranges.allocate(50), 0U);
}

TEST(OffsetAllocatorTest, NothingComesFromNothing) {
    OffsetAllocator empty;
    EXPECT_EQ(empty.allocate(1), std::nullopt);
    OffsetAllocator ranges(10);
    EXPECT_EQ(ranges.allocate(0), std::nullopt);
    ranges.deallocate(3, 0);
    EXPECT_EQ(ranges.used(), 0U);
}

TEST(OffsetAllocatorTest, MergesReturnedNeighbours) {
    OffsetAllocator ranges(90);
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(ranges.allocate(30).has_value());
    }
    ranges.deallocate(0, 30);
    ranges.deallocate(60, 30);
    EXPECT_EQ(ranges.free_ranges().size(), 2U);
    EXPECT_EQ(ranges.largest_free(), 30U);
    EXPECT_EQ(ranges.allocate(60), std::nullopt);
    ranges.deallocate(30, 30);
    EXPECT_EQ(ranges.free_ranges().size(), 1U);
    EXPECT_EQ(ranges.allocate(90), 0U);
}

TEST(OffsetAllocatorTest, TakesTheFirstRangeThatFits) {
    OffsetAllocator ranges(100);
    ASSERT_EQ(ranges.allocate(50), 0U);
    ASSERT_EQ(ranges.allocate(10), 50U);
    ranges.deallocate(0, 50);
    EXPECT_EQ(ranges.allocate(40), 0U); // not the tail of exactly 40
    EXPECT_EQ(ranges.allocate(40), 60U);
}

TEST(OffsetAllocatorTest, NeverHandsOutAnythingTwiceNorAllocatesAfterReserve) {
    constexpr std::uint64_t kCapacity = 4096;
    constexpr std::size_t kLive = 100;
    CountingResource resource;
    BasicOffsetAllocator<PmrAllocator<Interval<std::uint64_t>>> ranges(&resource);
    ranges.reserve(kLive + 1);
    ranges.reset(kCapacity);
    const int allocations = resource.allocations;
    Xoshiro256PlusPlus rng(8);
    std::vector<bool> taken(kCapacity);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    std::uint64_t used = 0;
    for (int step = 0; step < 20000; ++step) {
        if (live.size() < kLive && (live.empty() || uniform_below(rng, 5) < 3)) {
            const std::uint64_t size = 1 + uniform_below(rng, 80);
            const std::optional<std::uint64_t> offset = ranges.allocate(size);
            ASSERT_EQ(offset.has_value(), ranges.largest_free() >= size || offset.has_value());
            if (!offset) {
                continue;
            }
            ASSERT_LE(*offset + size, kCapacity);
            for (std::uint64_t i = *offset; i < *offset + size; ++i) {
                ASSERT_FALSE(taken[static_cast<std::size_t>(i)]);
                taken[static_cast<std::size_t>(i)] = true;
            }
            live.emplace_back(*offset, size);
            used += size;
        } else {
            const auto index = static_cast<std::size_t>(uniform_below(rng, live.size()));
            std::swap(live[index], live.back());
            const auto [offset, size] = live.back();
            live.pop_back();
            for (std::uint64_t i = offset; i < offset + size; ++i) {
                taken[static_cast<std::size_t>(i)] = false;
            }
            ranges.deallocate(offset, size);
            used -= size;
        }
        ASSERT_EQ(ranges.used(), used);
        ASSERT_LE(ranges.free_ranges().size(), live.size() + 1);
    }
    for (const auto& [offset, size] : live) {
        ranges.deallocate(offset, size);
    }
    EXPECT_EQ(ranges.largest_free(), kCapacity);
    EXPECT_EQ(resource.allocations, allocations);
}

TEST(OffsetAllocatorDeathTest, ReturningTwiceIsChecked) {
    OffsetAllocator ranges(100);
    ASSERT_EQ(ranges.allocate(50), 0U);
    EXPECT_DEATH_IF_SUPPORTED(ranges.deallocate(40, 20), "partly free");
    EXPECT_DEATH_IF_SUPPORTED(ranges.deallocate(90, 20), "outside");
    EXPECT_DEATH_IF_SUPPORTED(ranges.deallocate(UINT64_MAX, 2), "outside");
}

} // namespace
} // namespace degitx
