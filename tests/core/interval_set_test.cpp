#include <degitx/core/interval_set.hpp>
#include <degitx/core/random.hpp>
#include <degitx/core/resource_allocator.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>

#include <cstdint>
#include <limits>
#include <vector>

namespace degitx {
namespace {

using Set = IntervalSet<std::uint64_t>;
using I = Interval<std::uint64_t>;

std::vector<I> intervals(const Set& set) {
    return {set.begin(), set.end()};
}

TEST(IntervalSetTest, InsertMergesOverlappingAndTouching) {
    Set set;
    EXPECT_TRUE(set.empty());
    EXPECT_EQ(set.insert(10, 20), 10U);
    EXPECT_EQ(set.insert(30, 40), 10U);
    EXPECT_EQ(intervals(set), (std::vector<I>{{10, 20}, {30, 40}}));
    EXPECT_EQ(set.insert(20, 25), 5U); // touches [10, 20)
    EXPECT_EQ(intervals(set), (std::vector<I>{{10, 25}, {30, 40}}));
    EXPECT_EQ(set.insert(15, 35), 5U); // fills the hole [25, 30) only
    EXPECT_EQ(intervals(set), (std::vector<I>{{10, 40}}));
    EXPECT_EQ(set.insert(12, 18), 0U);
    EXPECT_EQ(set.insert(0, 5), 5U);
    EXPECT_EQ(set.insert(50, 60), 10U);
    EXPECT_EQ(set.insert(0, 100), 100U - 5 - 30 - 10);
    EXPECT_EQ(intervals(set), (std::vector<I>{{0, 100}}));
    EXPECT_EQ(set.covered(), 100U);
    EXPECT_EQ(set.insert(7, 7), 0U); // empty interval
    EXPECT_EQ(set.size(), 1U);
}

TEST(IntervalSetTest, EraseSplitsAndTrims) {
    Set set;
    set.insert(0, 100);
    EXPECT_EQ(set.erase(40, 60), 20U);
    EXPECT_EQ(intervals(set), (std::vector<I>{{0, 40}, {60, 100}}));
    EXPECT_EQ(set.erase(30, 70), 20U);
    EXPECT_EQ(intervals(set), (std::vector<I>{{0, 30}, {70, 100}}));
    EXPECT_EQ(set.erase(0, 10), 10U);
    EXPECT_EQ(set.erase(90, 200), 10U);
    EXPECT_EQ(intervals(set), (std::vector<I>{{10, 30}, {70, 90}}));
    EXPECT_EQ(set.erase(30, 70), 0U); // only the hole
    EXPECT_EQ(set.erase(5, 95), 40U);
    EXPECT_TRUE(set.empty());
    EXPECT_EQ(set.covered(), 0U);
}

TEST(IntervalSetTest, Queries) {
    Set set;
    set.insert(10, 20);
    set.insert(30, 40);
    EXPECT_FALSE(set.contains(9));
    EXPECT_TRUE(set.contains(10));
    EXPECT_TRUE(set.contains(19));
    EXPECT_FALSE(set.contains(20));
    EXPECT_TRUE(set.contains(12, 18));
    EXPECT_TRUE(set.contains(10, 20));
    EXPECT_FALSE(set.contains(15, 25));
    EXPECT_FALSE(set.contains(15, 35));
    EXPECT_TRUE(set.contains(25, 25)); // empty range
    EXPECT_TRUE(set.intersects(15, 35));
    EXPECT_TRUE(set.intersects(39, 50));
    EXPECT_FALSE(set.intersects(20, 30));
    EXPECT_FALSE(set.intersects(40, 40));
    EXPECT_EQ(set.find(35), (I{30, 40}));
    EXPECT_FALSE(set.find(25).has_value());
    EXPECT_EQ(set.first_missing(0), 0U);
    EXPECT_EQ(set.first_missing(10), 20U);
    EXPECT_EQ(set.first_missing(15), 20U);
    EXPECT_EQ(set.first_missing(25), 25U);
    EXPECT_EQ(set.first_missing(30), 40U);
    EXPECT_EQ(set.front(), (I{10, 20}));
    EXPECT_EQ(set.back(), (I{30, 40}));
}

TEST(IntervalSetTest, Gaps) {
    Set set;
    set.insert(10, 20);
    set.insert(30, 40);
    EXPECT_EQ(set.gaps(0, 50), (std::vector<I>{{0, 10}, {20, 30}, {40, 50}}));
    EXPECT_EQ(set.gaps(15, 35), (std::vector<I>{{20, 30}}));
    EXPECT_EQ(set.gaps(12, 18), std::vector<I>{});
    EXPECT_EQ(set.gaps(20, 30), (std::vector<I>{{20, 30}}));
    EXPECT_EQ(set.gaps(5, 5), std::vector<I>{});
    EXPECT_EQ(Set{}.gaps(1, 3), (std::vector<I>{{1, 3}}));
}

TEST(IntervalSetTest, WorksAtTheEndOfTheRange) {
    constexpr std::uint8_t kMax = std::numeric_limits<std::uint8_t>::max();
    IntervalSet<std::uint8_t> set;
    EXPECT_EQ(set.insert(0, kMax), kMax);
    EXPECT_EQ(set.covered(), kMax);
    EXPECT_FALSE(set.contains(kMax)); // half-open: the maximum is never in the set
    EXPECT_EQ(set.first_missing(0), kMax);
    EXPECT_EQ(set.erase(100, kMax), kMax - 100);
}

TEST(IntervalSetTest, SignedValues) {
    IntervalSet<int> set;
    set.insert(-10, -5);
    set.insert(-5, 5);
    EXPECT_EQ(set.size(), 1U);
    EXPECT_EQ(set.covered(), 15);
    EXPECT_TRUE(set.contains(-1));
}

// Every operation agrees with a bitmap of the same range.
TEST(IntervalSetTest, MatchesABitmapUnderRandomOperations) {
    constexpr std::uint32_t kRange = 200;
    Xoshiro256PlusPlus rng(7);
    IntervalSet<std::uint32_t> set;
    std::vector<bool> model(kRange, false);
    for (int step = 0; step < 5000; ++step) {
        auto a = static_cast<std::uint32_t>(uniform_below(rng, kRange + 1));
        auto b = static_cast<std::uint32_t>(uniform_below(rng, kRange + 1));
        if (a > b) {
            std::swap(a, b);
        }
        std::uint32_t expected = 0;
        if (bernoulli(rng, 0.5)) {
            for (std::uint32_t i = a; i < b; ++i) {
                expected += model[i] ? 0U : 1U;
                model[i] = true;
            }
            ASSERT_EQ(set.insert(a, b), expected);
        } else {
            for (std::uint32_t i = a; i < b; ++i) {
                expected += model[i] ? 1U : 0U;
                model[i] = false;
            }
            ASSERT_EQ(set.erase(a, b), expected);
        }
        std::uint32_t covered = 0;
        for (std::uint32_t i = 0; i < kRange; ++i) {
            ASSERT_EQ(set.contains(i), model[i]) << i;
            covered += model[i] ? 1U : 0U;
        }
        ASSERT_EQ(set.covered(), covered);
        // Disjoint, sorted, not touching.
        for (auto it = set.begin(); it != set.end(); ++it) {
            ASSERT_LT(it->begin, it->end);
            if (it != set.begin()) {
                ASSERT_LT(std::prev(it)->end, it->begin);
            }
        }
        std::uint32_t missing = 0;
        set.for_each_gap(a, b, [&](std::uint32_t gb, std::uint32_t ge) {
            for (std::uint32_t i = gb; i < ge; ++i) {
                ASSERT_FALSE(model[i]);
            }
            missing += ge - gb;
        });
        std::uint32_t model_missing = 0;
        for (std::uint32_t i = a; i < b; ++i) {
            model_missing += model[i] ? 0U : 1U;
        }
        ASSERT_EQ(missing, model_missing);
    }
}

TEST(IntervalSetTest, EraseFrontShortensOneInterval) {
    Set set;
    set.insert(10, 20);
    set.insert(30, 40);
    set.erase_front(set.begin(), 0);
    EXPECT_EQ(set.covered(), 20U);
    set.erase_front(set.begin() + 1, 4);
    EXPECT_FALSE(set.intersects(30, 34));
    EXPECT_TRUE(set.contains(34, 40));
    set.erase_front(set.begin(), 10);
    EXPECT_EQ(set.size(), 1U);
    EXPECT_EQ(set.covered(), 6U);
}

TEST(IntervalSetTest, StaysOffTheHeapAfterReserve) {
    test::CountingResource resource;
    IntervalSet<std::uint32_t, ResourceAllocator<Interval<std::uint32_t>>> set(&resource);
    set.reserve(50);
    EXPECT_GE(set.capacity(), 50U);
    const int allocations = resource.allocations;
    for (int round = 0; round < 3; ++round) {
        for (std::uint32_t i = 0; i < 50; ++i) {
            set.insert(i * 10, i * 10 + 5);
        }
        EXPECT_EQ(set.size(), 50U);
        set.clear();
    }
    EXPECT_EQ(resource.allocations, allocations);
    EXPECT_EQ(set.get_allocator().resource(), &resource);
}

#if DEGITX_ASSERTS_ENABLED
TEST(IntervalSetDeathTest, ReversedIntervalIsAsserted) {
    Set set;
    EXPECT_DEATH_IF_SUPPORTED(set.insert(5, 4), "begin <= end");
    EXPECT_DEATH_IF_SUPPORTED(set.erase(5, 4), "begin <= end");
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(set.front()), "empty");
}
#endif

} // namespace
} // namespace degitx
