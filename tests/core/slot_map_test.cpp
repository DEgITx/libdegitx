#include <degitx/core/hash_map.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/random.hpp>
#include <degitx/core/slot_map.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>
#include <support/tracked.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace degitx {

namespace detail {
struct SlotMapTestAccess {
    template <class Map>
    static auto& generations(Map& map) {
        return map.generations_;
    }
};
} // namespace detail

namespace {

using test::CountingResource;
using test::ThrowingMoveTracked;
using test::Tracked;

template <class T>
using PmrSlotMap = SlotMap<T, T, PmrAllocator<T>>;

static_assert(sizeof(SlotMap<int>) == 2 * sizeof(void*) + 4 * sizeof(std::uint32_t));
static_assert(!std::is_copy_constructible_v<SlotMap<int>>); // clone() copies
static_assert(!std::is_copy_assignable_v<SlotMap<int>>);
static_assert(std::is_nothrow_move_constructible_v<SlotMap<ThrowingMoveTracked>>);
static_assert(std::is_nothrow_move_assignable_v<SlotMap<ThrowingMoveTracked>>);

class SlotMapTest : public ::testing::Test {
protected:
    void SetUp() override {
        Tracked::reset();
        ThrowingMoveTracked::reset();
    }
    void TearDown() override {
        EXPECT_EQ(Tracked::counters.alive, 0) << "leaked or double-destroyed elements";
        EXPECT_EQ(ThrowingMoveTracked::counters.alive, 0);
    }
};

TEST_F(SlotMapTest, InsertGetErase) {
    SlotMap<std::string> map;
    EXPECT_TRUE(map.empty());
    const auto a = map.insert("a");
    const auto b = map.emplace(3, 'b');
    EXPECT_EQ(map.size(), 2U);
    EXPECT_FALSE(a.is_null());
    EXPECT_NE(a, b);
    EXPECT_EQ(map[a], "a");
    EXPECT_EQ(*map.get(b), "bbb");
    EXPECT_TRUE(map.contains(a));
    EXPECT_TRUE(map.erase(a));
    EXPECT_FALSE(map.erase(a));
    EXPECT_FALSE(map.contains(a));
    EXPECT_EQ(map.get(a), nullptr);
    EXPECT_EQ(map.size(), 1U);
    EXPECT_EQ(map.get(SlotMap<std::string>::Key{}), nullptr); // null key
}

TEST_F(SlotMapTest, StaleKeyDoesNotSeeTheNewOccupant) {
    SlotMap<int> map;
    const auto old_key = map.insert(1);
    map.erase(old_key);
    const auto new_key = map.insert(2);
    EXPECT_EQ(new_key.index(), old_key.index()); // the slot is reused...
    EXPECT_NE(new_key.generation(), old_key.generation());
    EXPECT_EQ(map.get(old_key), nullptr); // ...but the old key does not match
    EXPECT_EQ(map[new_key], 2);
}

TEST_F(SlotMapTest, KeysSurviveGrowthAndRoundTripThroughBits) {
    SlotMap<Tracked> map;
    std::vector<SlotMap<Tracked>::Key> keys;
    for (int i = 0; i < 100; ++i) {
        keys.push_back(map.emplace(i));
    }
    EXPECT_GE(map.capacity(), 100U);
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(map[keys[static_cast<std::size_t>(i)]].value(), i);
        const auto restored =
            SlotMap<Tracked>::Key::from_bits(keys[static_cast<std::size_t>(i)].to_bits());
        EXPECT_EQ(restored, keys[static_cast<std::size_t>(i)]);
    }
}

TEST_F(SlotMapTest, IterationVisitsLiveObjectsWithTheirKeys) {
    SlotMap<int> map;
    std::vector<SlotMap<int>::Key> keys;
    for (int i = 0; i < 10; ++i) {
        keys.push_back(map.insert(i));
    }
    map.erase(keys[3]);
    map.erase(keys[0]);
    std::vector<int> seen;
    for (auto it = map.begin(); it != map.end(); ++it) {
        seen.push_back(*it);
        EXPECT_EQ(map.get(it.key()), &*it);
    }
    EXPECT_EQ(seen, (std::vector<int>{1, 2, 4, 5, 6, 7, 8, 9}));
    int sum = 0;
    for (const int value : std::as_const(map)) {
        sum += value;
    }
    EXPECT_EQ(sum, 42);
    // erase(iterator) continues with the next object.
    for (auto it = map.begin(); it != map.end();) {
        it = (*it % 2 == 0) ? map.erase(it) : std::next(it);
    }
    seen.assign(map.begin(), map.end());
    EXPECT_EQ(seen, (std::vector<int>{1, 5, 7, 9}));
}

TEST_F(SlotMapTest, EraseIfTakeAndClear) {
    SlotMap<std::unique_ptr<int>> map;
    const auto a = map.emplace(std::make_unique<int>(1));
    const auto b = map.emplace(std::make_unique<int>(2));
    const auto c = map.emplace(std::make_unique<int>(3));
    EXPECT_EQ(map.erase_if([](const std::unique_ptr<int>& p) { return *p == 2; }), 1U);
    EXPECT_FALSE(map.contains(b));
    std::optional<std::unique_ptr<int>> taken = map.take(a);
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(**taken, 1);
    EXPECT_FALSE(map.take(a).has_value());
    map.clear();
    EXPECT_TRUE(map.empty());
    EXPECT_FALSE(map.contains(c)); // clear() invalidates every key
    const auto d = map.emplace(std::make_unique<int>(4));
    EXPECT_FALSE(map.contains(c));
    EXPECT_EQ(*map[d], 4);
}

TEST_F(SlotMapTest, CloneKeepsKeysMoveTransfers) {
    SlotMap<Tracked> map;
    const auto a = map.emplace(1);
    const auto b = map.emplace(2);
    map.erase(a);
    const SlotMap<Tracked> copy = map.clone();
    EXPECT_EQ(copy.size(), 1U);
    EXPECT_EQ(copy[b].value(), 2);
    EXPECT_FALSE(copy.contains(a));
    SlotMap<Tracked> moved = std::move(map);
    EXPECT_EQ(moved[b].value(), 2);
    EXPECT_TRUE(map.empty()); // NOLINT(bugprone-use-after-move): moved-from is empty
    const auto c = map.emplace(3);
    EXPECT_EQ(map[c].value(), 3);
    SlotMap<Tracked> assigned;
    assigned = copy.clone();
    EXPECT_EQ(assigned[b].value(), 2);
    // The copy has room for a slot of its own after its free slots.
    SlotMap<Tracked> copy2 = copy.clone();
    const auto d = copy2.emplace(4);
    const auto e = copy2.emplace(5);
    EXPECT_EQ(copy2[d].value(), 4);
    EXPECT_EQ(copy2[e].value(), 5);
    EXPECT_EQ(copy2[b].value(), 2);
}

TEST_F(SlotMapTest, GrowthIsStronglyExceptionSafe) {
    SlotMap<ThrowingMoveTracked> map;
    std::vector<SlotMap<ThrowingMoveTracked>::Key> keys;
    for (int i = 0; i < 8; ++i) {
        keys.push_back(map.emplace(i));
    }
    ASSERT_EQ(map.size(), map.capacity());         // the next emplace grows
    ThrowingMoveTracked::counters.throw_after = 3; // a copy during growth throws
    EXPECT_THROW(map.emplace(ThrowingMoveTracked(99)), std::runtime_error);
    ThrowingMoveTracked::counters.throw_after = -1;
    EXPECT_EQ(map.size(), 8U);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(map[keys[static_cast<std::size_t>(i)]].value(), i);
    }
    const auto added = map.emplace(8);
    EXPECT_EQ(map[added].value(), 8);
}

TEST_F(SlotMapTest, EmplaceArgumentMayReferToAnObjectThatMoves) {
    SlotMap<std::string> map;
    std::vector<SlotMap<std::string>::Key> keys;
    for (int i = 0; i < 8; ++i) {
        keys.push_back(map.insert(std::string(40, static_cast<char>('a' + i))));
    }
    const auto copy = map.insert(map[keys[0]]); // grows while copying from an element
    EXPECT_EQ(map[copy], std::string(40, 'a'));
}

TEST_F(SlotMapTest, GenerationWrapRetiresTheSlot) {
    SlotMap<int> map;
    const auto first = map.insert(1);
    // Jump the slot to the last generations instead of 2^31 erase/insert rounds.
    detail::SlotMapTestAccess::generations(map)[first.index()] = 0xfffffffdU;
    const auto late =
        SlotMap<int>::Key::from_bits((std::uint64_t{0xfffffffdU} << 32) | first.index());
    ASSERT_TRUE(map.contains(late));
    ASSERT_FALSE(map.contains(first));
    map.erase(late);
    const auto last = map.insert(2); // reuses the slot with the last live generation
    ASSERT_EQ(last.index(), first.index());
    ASSERT_EQ(last.generation(), 0xffffffffU);
    map.erase(last); // the generation wraps to 0: the slot is retired, not reused
    const auto next = map.insert(3);
    EXPECT_NE(next.index(), first.index());
    for (const auto key : {first, late, last}) {
        EXPECT_FALSE(map.contains(key));
    }
    EXPECT_EQ(map.size(), 1U);
    EXPECT_EQ(std::distance(map.begin(), map.end()), 1);
    map.clear(); // clear() does not bring the retired slot back either
    const auto after_clear = map.insert(4);
    EXPECT_NE(after_clear.index(), first.index());
}

TEST_F(SlotMapTest, StaleKeysAreDistinctFromLiveOnes) {
    // Differential test against a hash map of key -> value.
    SlotMap<int> map;
    std::unordered_map<std::uint64_t, int> model;
    std::vector<SlotMap<int>::Key> stale;
    Xoshiro256PlusPlus rng(3);
    for (int step = 0; step < 20000; ++step) {
        if (model.empty() || bernoulli(rng, 0.55)) {
            const int value = step;
            const auto key = map.insert(value);
            ASSERT_FALSE(model.contains(key.to_bits()));
            model[key.to_bits()] = value;
        } else {
            auto it = model.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(uniform_below(rng, model.size())));
            const auto key = SlotMap<int>::Key::from_bits(it->first);
            ASSERT_TRUE(map.erase(key));
            stale.push_back(key);
            model.erase(it);
        }
        ASSERT_EQ(map.size(), model.size());
    }
    for (const auto& [bits, value] : model) {
        ASSERT_EQ(map[SlotMap<int>::Key::from_bits(bits)], value);
    }
    for (const auto key : stale) {
        ASSERT_FALSE(map.contains(key));
    }
}

TEST_F(SlotMapTest, KeyWithTheGenerationOfAFreeSlotMatchesNothing) {
    // No map hands out such a key, but from_bits() takes any number.
    SlotMap<Tracked> map;
    const auto key = map.emplace(1);
    map.erase(key);
    const auto forged =
        SlotMap<Tracked>::Key::from_bits((std::uint64_t{key.generation() + 1} << 32) | key.index());
    EXPECT_TRUE(forged.is_null());
    EXPECT_FALSE(map.contains(forged));
    EXPECT_EQ(map.get(forged), nullptr);
    EXPECT_FALSE(map.erase(forged)); // would destroy the object a second time
    EXPECT_FALSE(map.take(forged).has_value());
}

TEST_F(SlotMapTest, TryEmplaceNeverGrows) {
    SlotMap<std::unique_ptr<int>> none;
    EXPECT_TRUE(none.try_emplace().is_null()); // no block at all
    EXPECT_EQ(none.capacity(), 0U);

    SlotMap<std::unique_ptr<int>> map(3);
    ASSERT_EQ(map.capacity(), 3U); // exactly
    const auto a = map.try_emplace(std::make_unique<int>(1));
    const auto b = map.try_emplace(std::make_unique<int>(2));
    const auto c = map.try_emplace(std::make_unique<int>(3));
    EXPECT_EQ(*map[a] + *map[b] + *map[c], 6);
    auto extra = std::make_unique<int>(4);
    EXPECT_TRUE(map.try_emplace(std::move(extra)).is_null());
    ASSERT_NE(extra, nullptr); // NOLINT(bugprone-use-after-move): a full map leaves it alone
    EXPECT_EQ(map.size(), 3U);
    EXPECT_EQ(map.capacity(), 3U);
    map.erase(b);
    const auto d = map.try_emplace(std::move(extra));
    ASSERT_FALSE(d.is_null());
    EXPECT_EQ(d.index(), b.index());
    EXPECT_FALSE(map.contains(b));
    EXPECT_EQ(*map[d], 4);
    EXPECT_TRUE(map.try_emplace().is_null());
    EXPECT_FALSE(map.emplace().is_null()); // emplace() does grow
    EXPECT_EQ(*map[a], 1);
}

TEST_F(SlotMapTest, APoolOfFixedSizeNeitherAllocatesNorMoves) {
    constexpr std::size_t kCapacity = 50;
    CountingResource resource;
    {
        PmrSlotMap<Tracked> map(kCapacity, &resource);
        EXPECT_EQ(resource.allocations, 1);
        std::unordered_map<std::uint64_t, std::pair<int, const Tracked*>> model;
        Xoshiro256PlusPlus rng(5);
        int full = 0;
        for (int step = 0; step < 20000; ++step) {
            if (model.empty() || bernoulli(rng, 0.52)) {
                const auto key = map.try_emplace(step);
                ASSERT_EQ(key.is_null(), model.size() == kCapacity);
                if (key.is_null()) {
                    ++full;
                } else {
                    model[key.to_bits()] = {step, map.get(key)};
                }
            } else {
                auto it = model.begin();
                std::advance(it, static_cast<std::ptrdiff_t>(uniform_below(rng, model.size())));
                const auto key = PmrSlotMap<Tracked>::Key::from_bits(it->first);
                ASSERT_EQ(map.get(key), it->second.second); // where it was created
                ASSERT_EQ(map[key].value(), it->second.first);
                ASSERT_TRUE(map.erase(key));
                model.erase(it);
            }
            ASSERT_EQ(map.size(), model.size());
        }
        EXPECT_GT(full, 100);
        EXPECT_EQ(resource.allocations, 1);
        EXPECT_EQ(Tracked::counters.moved + Tracked::counters.copied, 0);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST_F(SlotMapTest, OneAllocationPerBlockThatTravelsWithTheMap) {
    CountingResource first;
    CountingResource second;
    {
        PmrSlotMap<Tracked> map(&first);
        EXPECT_EQ(first.allocations, 0);
        const auto a = map.emplace(1); // 8 slots
        EXPECT_EQ(first.allocations, 1);
        for (int i = 0; i < 8; ++i) {
            map.emplace(i); // the last one needs 16
        }
        EXPECT_EQ(first.allocations, 2);

        PmrSlotMap<Tracked> other(&second);
        other.emplace(7);
        const int moved = Tracked::counters.moved;
        other = std::move(map); // from another resource: by pointer all the same
        EXPECT_EQ(Tracked::counters.moved, moved);
        EXPECT_EQ(second.bytes, 0);
        EXPECT_EQ(first.allocations, 2);
        EXPECT_EQ(other.get_allocator().resource(), &first);
        EXPECT_EQ(other[a].value(), 1);

        const PmrSlotMap<Tracked> copy = other.clone(&second);
        EXPECT_EQ(first.allocations, 2);
        EXPECT_EQ(second.allocations, 2);
        EXPECT_EQ(copy.capacity(), other.capacity());
        EXPECT_EQ(copy[a].value(), 1);
        EXPECT_EQ(copy.size(), 9U);
        EXPECT_TRUE(PmrSlotMap<Tracked>(&second).clone().empty());
        EXPECT_EQ(second.allocations, 2); // nothing to copy, nothing to allocate
    }
    EXPECT_EQ(first.bytes, 0);
    EXPECT_EQ(second.bytes, 0);
}

template <class T>
void grows_from_every_size() {
    // Behind objects of any size and number the generations have to be aligned, and the objects
    // themselves in the block (UBSan and ASan look at the rest).
    for (std::size_t count = 1; count < 20; ++count) {
        SlotMap<T> map(count);
        std::vector<typename SlotMap<T>::Key> keys;
        for (std::size_t i = 0; i < 3 * count; ++i) {
            keys.push_back(map.emplace(T{static_cast<char>(i)}));
        }
        const SlotMap<T> copy = map.clone();
        for (std::size_t i = 0; i < keys.size(); ++i) {
            ASSERT_EQ(map[keys[i]].value, static_cast<char>(i));
            ASSERT_EQ(copy[keys[i]].value, static_cast<char>(i));
            ASSERT_EQ(reinterpret_cast<std::uintptr_t>(map.get(keys[i])) % alignof(T), 0U);
        }
    }
}

TEST_F(SlotMapTest, ObjectsOfAnySizeAndAlignment) {
    struct Small {
        char value;
    };
    struct Odd {
        char value;
        char rest[6] = {};
    };
    struct alignas(64) Wide {
        char value;
        char rest[63] = {}; // spelled out: MSVC warns about padding
    };
    grows_from_every_size<Small>();
    grows_from_every_size<Odd>();
    grows_from_every_size<Wide>();
}

TEST_F(SlotMapTest, GrowthKeepsFreeSlotsAndTheirOrder) {
    SlotMap<Tracked> map;
    std::vector<SlotMap<Tracked>::Key> keys;
    for (int i = 0; i < 8; ++i) {
        keys.push_back(map.emplace(i));
    }
    map.erase(keys[2]);
    map.erase(keys[5]);
    map.reserve(100); // moves the objects around the holes
    EXPECT_EQ(map.capacity(), 100U);
    EXPECT_EQ(Tracked::counters.alive, 6);
    EXPECT_EQ(map[keys[7]].value(), 7);
    EXPECT_FALSE(map.contains(keys[2]));
    EXPECT_EQ(map.emplace(50).index(), keys[5].index()); // last freed first
    EXPECT_EQ(map.emplace(20).index(), keys[2].index());
    EXPECT_EQ(map.emplace(80).index(), 8U);
}

TEST_F(SlotMapTest, CloneIsExceptionSafe) {
    CountingResource resource;
    {
        PmrSlotMap<ThrowingMoveTracked> map(&resource);
        const auto first = map.emplace(0);
        for (int i = 1; i < 8; ++i) {
            map.emplace(i);
        }
        map.erase(first);
        const std::ptrdiff_t bytes = resource.bytes;
        ThrowingMoveTracked::counters.throw_after = 3;
        EXPECT_THROW(static_cast<void>(map.clone()), std::runtime_error);
        ThrowingMoveTracked::counters.throw_after = -1;
        EXPECT_EQ(resource.bytes, bytes);
        EXPECT_EQ(ThrowingMoveTracked::counters.alive, 7);
        EXPECT_EQ(map.clone().size(), 7U);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST_F(SlotMapTest, AThrowingConstructorChangesNothing) {
    SlotMap<ThrowingMoveTracked> map(2);
    const auto a = map.emplace(1);
    const auto b = map.emplace(2);
    map.erase(a);
    const ThrowingMoveTracked value(3);
    ThrowingMoveTracked::counters.throw_after = 0;
    EXPECT_THROW(map.insert(value), std::runtime_error); // into a free slot
    ThrowingMoveTracked::counters.throw_after = -1;
    EXPECT_EQ(map.size(), 1U);
    const auto c = map.insert(value);
    EXPECT_EQ(c.index(), a.index());
    EXPECT_EQ(map[b].value() + map[c].value(), 5);
}

TEST_F(SlotMapTest, KeysOfDifferentTagsAreDifferentTypes) {
    struct ConnectionTag {};
    static_assert(!std::is_same_v<SlotMap<int>::Key, SlotMap<int, ConnectionTag>::Key>);
    HashMap<SlotMap<int>::Key, int> index;
    SlotMap<int> map;
    const auto key = map.insert(5);
    index[key] = 7;
    EXPECT_EQ(*index.get(key), 7);
}

TEST(SlotMapDeathTest, StaleKeyWithSubscriptIsChecked) {
    SlotMap<int> map;
    const auto key = map.insert(1);
    map.erase(key);
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(map[key]), "stale or null key");
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(map[SlotMap<int>::Key{}]), "stale or null key");
}

} // namespace
} // namespace degitx
