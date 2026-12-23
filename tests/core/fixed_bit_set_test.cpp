#include <degitx/core/bit_set.hpp>
#include <degitx/core/fixed_bit_set.hpp>
#include <degitx/core/random.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace degitx {
namespace {

static_assert(std::is_trivially_copyable_v<FixedBitSet<100>>);
static_assert(sizeof(FixedBitSet<1>) == 8);
static_assert(sizeof(FixedBitSet<64>) == 8);
static_assert(sizeof(FixedBitSet<65>) == 16);

// Usable at compile time, the reads as well as the writes.
constexpr FixedBitSet<130> make_mask() {
    FixedBitSet<130> bits;
    bits.set(0);
    bits.set(64);
    bits.set(129);
    bits.set(5, true);
    bits.set(5, false);
    return bits;
}
static_assert(make_mask().count() == 3);
static_assert(make_mask().find_next(1) == 64);
static_assert(make_mask()[129] && !make_mask()[5]);

TEST(FixedBitSetTest, StartsEmpty) {
    const FixedBitSet<70> bits;
    EXPECT_EQ(bits.size(), 70U);
    EXPECT_TRUE(bits.none());
    EXPECT_FALSE(bits.all());
    EXPECT_EQ(bits.find_first(), bits.npos);
    EXPECT_EQ(bits.find_first_unset(), 0U);
}

TEST(FixedBitSetTest, UnusedBitsStayClear) {
    FixedBitSet<70> bits;
    bits.set_all();
    EXPECT_EQ(bits.count(), 70U);
    EXPECT_TRUE(bits.all());
    EXPECT_EQ(bits.find_first_unset(), bits.npos);
    EXPECT_EQ(bits.find_next(70), bits.npos);
    EXPECT_EQ(bits.words()[1], 0x3fU);
    FixedBitSet<70> one_by_one;
    for (std::size_t i = 0; i < 70; ++i) {
        one_by_one.set(i);
    }
    EXPECT_EQ(bits, one_by_one);
    bits.reset_all();
    EXPECT_TRUE(bits.none());

    FixedBitSet<128> whole; // no unused bits at all
    whole.set_all();
    EXPECT_EQ(whole.count(), 128U);
    EXPECT_TRUE(whole.all());
}

TEST(FixedBitSetTest, SubsetAndIntersection) {
    FixedBitSet<100> present;
    FixedBitSet<100> required;
    EXPECT_TRUE(required.is_subset_of(present)); // nothing is required
    EXPECT_FALSE(required.intersects(present));
    present.set(3);
    present.set(99);
    required.set(99);
    EXPECT_TRUE(required.is_subset_of(present));
    EXPECT_FALSE(present.is_subset_of(required));
    EXPECT_TRUE(required.intersects(present));
    required.set(98);
    EXPECT_FALSE(required.is_subset_of(present));
}

// Every operation gives what BitSet gives.
template <std::size_t N>
void compare_with_bit_set() {
    SCOPED_TRACE(N);
    Xoshiro256PlusPlus rng(N);
    FixedBitSet<N> fixed[2];
    BitSet model[2] = {BitSet(N), BitSet(N)};
    const auto check = [](const FixedBitSet<N>& a, const BitSet& b) {
        ASSERT_TRUE(std::ranges::equal(a.words(), b.words()));
        ASSERT_EQ(a.count(), b.count());
        ASSERT_EQ(a.any(), b.any());
        ASSERT_EQ(a.all(), b.all());
        std::vector<std::size_t> visited;
        a.for_each_set([&visited](std::size_t i) { visited.push_back(i); });
        std::vector<std::size_t> expected;
        b.for_each_set([&expected](std::size_t i) { expected.push_back(i); });
        ASSERT_EQ(visited, expected);
    };
    for (int step = 0; step < 300; ++step) {
        const auto which = static_cast<std::size_t>(uniform_below(rng, 2));
        const auto index = static_cast<std::size_t>(uniform_below(rng, N));
        FixedBitSet<N>& a = fixed[which];
        BitSet& b = model[which];
        switch (uniform_below(rng, 8)) {
        case 0:
            a &= fixed[1 - which];
            b &= model[1 - which];
            break;
        case 1:
            a = a | fixed[1 - which];
            b = b | model[1 - which];
            break;
        case 2:
            a ^= fixed[1 - which];
            b ^= model[1 - which];
            break;
        case 3:
            a.subtract(fixed[1 - which]);
            b.subtract(model[1 - which]);
            break;
        case 4:
            a.flip(index);
            b.flip(index);
            break;
        case 5:
            a.reset(index);
            b.reset(index);
            break;
        default:
            a.set(index);
            b.set(index);
        }
        check(a, b);
        ASSERT_EQ(a.find_next(index), b.find_next(index));
        ASSERT_EQ(a.find_next_unset(index), b.find_next_unset(index));
        ASSERT_EQ(fixed[0].intersects(fixed[1]), model[0].intersects(model[1]));
        ASSERT_EQ(fixed[0].is_subset_of(fixed[1]), model[0].is_subset_of(model[1]));
        ASSERT_EQ(fixed[0] == fixed[1], model[0] == model[1]);
    }
}

TEST(FixedBitSetTest, MatchesBitSet) {
    compare_with_bit_set<1>();
    compare_with_bit_set<63>();
    compare_with_bit_set<64>();
    compare_with_bit_set<65>();
    compare_with_bit_set<256>();
    compare_with_bit_set<300>();
}

#if DEGITX_ASSERTS_ENABLED
TEST(FixedBitSetDeathTest, IndexIsAsserted) {
    FixedBitSet<70> bits;
    const std::size_t index = 70;
    EXPECT_DEATH_IF_SUPPORTED(bits.set(index), "index < N");
}
#endif

} // namespace
} // namespace degitx
