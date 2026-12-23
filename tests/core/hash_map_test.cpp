#include <degitx/core/hash_map.hpp>
#include <degitx/core/hash_set.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/random.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>
#include <support/tracked.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace degitx {

// Hash for Tracked keys: the held int.
template <bool NothrowMove>
struct Hash<test::BasicTracked<NothrowMove>> {
    [[nodiscard]] std::size_t operator()(const test::BasicTracked<NothrowMove>& t) const noexcept {
        return static_cast<std::size_t>(t.value());
    }
};

namespace {

using test::CountingResource;
using test::ThrowingMoveTracked;
using test::Tracked;

static_assert(std::forward_iterator<HashMap<int, int>::iterator>);
static_assert(std::forward_iterator<HashMap<int, int>::const_iterator>);
static_assert(std::forward_iterator<HashSet<int>::const_iterator>);
static_assert(!std::is_copy_constructible_v<HashMap<int, int>>); // clone() copies
static_assert(!std::is_copy_assignable_v<HashSet<int>>);
static_assert(std::is_nothrow_default_constructible_v<HashMap<int, int>>);
static_assert(std::is_nothrow_move_constructible_v<HashMap<int, int>>);
static_assert(std::is_nothrow_move_assignable_v<HashSet<int>>);
static_assert(sizeof(HashMap<int, int>) == 5 * sizeof(void*)); // std::allocator takes no room
static_assert(
    std::is_convertible_v<HashMap<int, int>::iterator, HashMap<int, int>::const_iterator>);

// A hasher that sends every key to the same group: every operation runs through collisions,
// tombstones and the probe sequence.
struct ConstantHash {
    std::size_t operator()(int) const noexcept { return 0x1234; }
};

// A transparent string hasher that counts how many keys it hashed.
struct CountingHash : Hash<std::string_view> {
    int* calls;
    explicit CountingHash(int* counter = nullptr) : calls(counter) {}
    std::size_t operator()(std::string_view text) const noexcept {
        if (calls != nullptr) {
            ++*calls;
        }
        return Hash<std::string_view>::operator()(text);
    }
};

class HashMapTest : public ::testing::Test {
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

TEST_F(HashMapTest, EmptyMapHoldsNoMemory) {
    HashMap<int, int> map;
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(map.capacity(), 0U);
    EXPECT_EQ(map.begin(), map.end());
    EXPECT_EQ(map.find(1), map.end());
    EXPECT_FALSE(map.contains(1));
    EXPECT_EQ(map.erase(1), 0U);
    EXPECT_EQ(map.get(1), nullptr);
    map.clear();
    map.shrink_to_fit();
    EXPECT_EQ(map.capacity(), 0U);
}

TEST_F(HashMapTest, InsertFindErase) {
    HashMap<int, std::string> map;
    const auto [it, inserted] = map.try_emplace(1, "one");
    EXPECT_TRUE(inserted);
    EXPECT_EQ(it->first, 1);
    EXPECT_EQ(it->second, "one");
    EXPECT_FALSE(map.try_emplace(1, "uno").second);
    EXPECT_EQ(map[1], "one");
    map[2] = "two";
    EXPECT_TRUE(map.insert({3, "three"}).second);
    EXPECT_FALSE(map.insert({3, "tres"}).second);
    EXPECT_TRUE(map.emplace(4, 3, 'x').second);
    EXPECT_EQ(*map.get(4), "xxx");
    EXPECT_EQ(map.size(), 4U);
    EXPECT_EQ(map.capacity(), 16U);
    EXPECT_EQ(map.count(2), 1U);
    EXPECT_EQ(map.find(2)->second, "two");
    EXPECT_EQ(map.erase(2), 1U);
    EXPECT_EQ(map.erase(2), 0U);
    EXPECT_EQ(map.find(2), map.end());
    EXPECT_EQ(map.size(), 3U);
    const auto assigned = map.insert_or_assign(3, std::string("tres"));
    EXPECT_FALSE(assigned.second);
    EXPECT_EQ(map[3], "tres");
    EXPECT_TRUE(map.insert_or_assign(5, std::string("five")).second);
}

TEST_F(HashMapTest, GrowsAndKeepsEveryElement) {
    HashMap<std::uint64_t, std::uint64_t> map;
    for (std::uint64_t i = 0; i < 10000; ++i) {
        map[i * 7919] = i;
    }
    EXPECT_EQ(map.size(), 10000U);
    EXPECT_GE(map.capacity() - map.capacity() / 8, 10000U);
    for (std::uint64_t i = 0; i < 10000; ++i) {
        ASSERT_EQ(*map.get(i * 7919), i);
    }
    EXPECT_EQ(std::distance(map.begin(), map.end()), 10000);
}

TEST_F(HashMapTest, ReserveAvoidsRebuilds) {
    HashMap<int, int> map;
    map.reserve(1000);
    const std::size_t capacity = map.capacity();
    EXPECT_GE(capacity - capacity / 8, 1000U);
    for (int i = 0; i < 1000; ++i) {
        map[i] = i;
    }
    EXPECT_EQ(map.capacity(), capacity);
    map.clear();
    EXPECT_EQ(map.capacity(), capacity); // clear keeps the slots
    map.shrink_to_fit();
    EXPECT_EQ(map.capacity(), 0U);
}

TEST_F(HashMapTest, CollisionsAndTombstones) {
    HashMap<int, int, ConstantHash> map;
    for (int i = 0; i < 100; ++i) {
        map[i] = i; // every key probes from the same group
    }
    for (int i = 0; i < 100; i += 2) {
        EXPECT_EQ(map.erase(i), 1U);
    }
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(map.contains(i), i % 2 == 1) << i;
    }
    // Churn: inserts reuse tombstones or rebuild at the same size, never grow without bound.
    const std::size_t capacity = map.capacity();
    for (int round = 0; round < 50; ++round) {
        for (int i = 1000; i < 1040; ++i) {
            map[i] = i;
        }
        for (int i = 1000; i < 1040; ++i) {
            map.erase(i);
        }
    }
    EXPECT_EQ(map.size(), 50U);
    EXPECT_LE(map.capacity(), capacity);
    for (int i = 1; i < 100; i += 2) {
        EXPECT_EQ(*map.get(i), i);
    }
}

TEST_F(HashMapTest, IteratorEraseAndEraseIf) {
    HashMap<int, int> map;
    for (int i = 0; i < 100; ++i) {
        map[i] = i * i;
    }
    for (auto it = map.begin(); it != map.end();) {
        if (it->first % 3 == 0) {
            map.erase(it++); // the slot is not reused by erase, so `it++` stays valid
        } else {
            ++it;
        }
    }
    EXPECT_EQ(map.size(), 66U);
    EXPECT_EQ(erase_if(map, [](const auto& element) { return element.second > 1000; }),
              45U); // keys 32..99, not multiples of 3
    for (const auto& [key, value] : map) {
        EXPECT_NE(key % 3, 0);
        EXPECT_LE(value, 1000);
    }
    EXPECT_EQ(map.size(), 21U);
}

TEST_F(HashMapTest, HeterogeneousLookupDoesNotBuildKeys) {
    int hashes = 0;
    HashMap<std::string, int, CountingHash> map(0, CountingHash(&hashes));
    map["alpha"] = 1; // constructs the key once
    map.try_emplace(std::string_view("beta"), 2);
    EXPECT_EQ(map.find(std::string_view("alpha"))->second, 1);
    EXPECT_TRUE(map.contains("beta"));
    EXPECT_EQ(*map.get(std::string_view("beta")), 2);
    EXPECT_EQ(map.count("gamma"), 0U);
    EXPECT_FALSE(map.try_emplace(std::string_view("alpha"), 5).second);
    EXPECT_EQ(map.erase(std::string_view("alpha")), 1U);
    EXPECT_GT(hashes, 0);
    // A long key: the lookup path must not allocate a std::string.
    const std::string_view long_key = "a key long enough to need a heap block in any std::string";
    map.try_emplace(long_key, 3);
    EXPECT_EQ(*map.get(long_key), 3);
}

TEST_F(HashMapTest, ElementsAreDestroyedExactlyOnce) {
    {
        HashMap<int, Tracked> map;
        for (int i = 0; i < 200; ++i) {
            map.try_emplace(i, i);
        }
        for (int i = 0; i < 200; i += 3) {
            map.erase(i);
        }
        HashMap<int, Tracked> copy = map.clone();
        EXPECT_EQ(copy, map);
        HashMap<int, Tracked> moved = std::move(map);
        EXPECT_EQ(moved, copy);
        copy.clear();
        EXPECT_TRUE(copy.empty());
        moved = copy.clone();
        EXPECT_TRUE(moved.empty());
    }
    EXPECT_EQ(Tracked::counters.alive, 0);
}

TEST_F(HashMapTest, RebuildMovesKeysInsteadOfCopying) {
    HashMap<Tracked, Tracked> map;
    for (int i = 0; i < 1000; ++i) {
        map.try_emplace(Tracked(i), i);
    }
    EXPECT_EQ(Tracked::counters.copied, 0); // keys are const in value_type, yet never copied
}

TEST_F(HashMapTest, RebuildIsStronglyExceptionSafe) {
    HashMap<int, ThrowingMoveTracked> map;
    for (int i = 0; i < 14; ++i) { // 14 = 7/8 of 16: the next insert rebuilds
        map.try_emplace(i, i);
    }
    ASSERT_EQ(map.capacity(), 16U);
    ThrowingMoveTracked::counters.throw_after = 5; // a copy during the rebuild throws
    EXPECT_THROW(map.try_emplace(100, 100), std::runtime_error);
    ThrowingMoveTracked::counters.throw_after = -1;
    EXPECT_EQ(map.size(), 14U);
    EXPECT_EQ(map.capacity(), 16U);
    for (int i = 0; i < 14; ++i) {
        EXPECT_EQ(map.get(i)->value(), i);
    }
    EXPECT_FALSE(map.contains(100));
    map.try_emplace(100, 100);
    EXPECT_EQ(map.get(100)->value(), 100);
}

TEST_F(HashMapTest, FailedConstructionLeavesTheMapUnchanged) {
    HashMap<int, ThrowingMoveTracked> map;
    map.try_emplace(1, 1);
    const ThrowingMoveTracked source(2);
    ThrowingMoveTracked::counters.throw_after = 0;
    EXPECT_THROW(map.try_emplace(2, source), std::runtime_error);
    ThrowingMoveTracked::counters.throw_after = -1;
    EXPECT_EQ(map.size(), 1U);
    EXPECT_FALSE(map.contains(2));
    map.try_emplace(2, source);
    EXPECT_EQ(map.get(2)->value(), 2);
}

TEST_F(HashMapTest, ArgumentMayReferToAnElementThatMovesInARebuild) {
    HashMap<int, std::string> map;
    for (int i = 0; i < 14; ++i) {
        map.try_emplace(i, std::string(40, static_cast<char>('a' + i)));
    }
    ASSERT_EQ(map.capacity(), 16U);
    map.try_emplace(100, map[0]); // rebuilds while copying from an element
    EXPECT_EQ(map[100], std::string(40, 'a'));
    EXPECT_GT(map.capacity(), 16U);
}

TEST_F(HashMapTest, MoveOnlyValues) {
    HashMap<int, std::unique_ptr<int>> map;
    for (int i = 0; i < 100; ++i) {
        map.try_emplace(i, std::make_unique<int>(i));
    }
    EXPECT_EQ(**map.get(42), 42);
    HashMap<int, std::unique_ptr<int>> moved = std::move(map);
    EXPECT_EQ(**moved.get(99), 99);
}

TEST_F(HashMapTest, StdHashIsMixedBeforeUse) {
    // libstdc++'s std::hash<int> is the identity: without mixing, sequential keys would fill
    // groups in order and h2 would be the key's low bits. Correctness must not depend on it.
    HashMap<int, int, std::hash<int>> map;
    for (int i = 0; i < 5000; ++i) {
        map[i << 8] = i;
    }
    for (int i = 0; i < 5000; ++i) {
        ASSERT_EQ(*map.get(i << 8), i);
    }
}

TEST_F(HashMapTest, MatchesStdUnorderedMapUnderRandomOperations) {
    HashMap<std::uint32_t, std::uint32_t> map;
    std::unordered_map<std::uint32_t, std::uint32_t> model;
    Xoshiro256PlusPlus rng(11);
    for (int step = 0; step < 200000; ++step) {
        const auto key = static_cast<std::uint32_t>(uniform_below(rng, 3000));
        switch (uniform_below(rng, 4)) {
        case 0:
        case 1: {
            const auto value = static_cast<std::uint32_t>(rng());
            map.insert_or_assign(key, value);
            model[key] = value;
            break;
        }
        case 2:
            ASSERT_EQ(map.erase(key), model.erase(key));
            break;
        default: {
            const std::uint32_t* found = map.get(key);
            const auto it = model.find(key);
            ASSERT_EQ(found != nullptr, it != model.end());
            if (found != nullptr) {
                ASSERT_EQ(*found, it->second);
            }
        }
        }
        ASSERT_EQ(map.size(), model.size());
    }
    std::size_t visited = 0;
    for (const auto& [key, value] : map) {
        ASSERT_EQ(model.at(key), value);
        ++visited;
    }
    EXPECT_EQ(visited, model.size());
}

TEST_F(HashMapTest, EqualityIgnoresOrderAndCapacity) {
    HashMap<int, int> a{{1, 10}, {2, 20}, {3, 30}};
    HashMap<int, int> b;
    b.reserve(1000);
    b[3] = 30;
    b[1] = 10;
    b[2] = 20;
    EXPECT_EQ(a, b);
    b[2] = 21;
    EXPECT_NE(a, b);
    b.erase(2);
    EXPECT_NE(a, b);
}

// --- Allocators and rebuilds in place ----------------------------------------------------------

template <class K, class V, class Hasher = Hash<K>>
using ResourceMap = HashMap<K, V, Hasher, std::equal_to<>, PmrAllocator<std::pair<const K, V>>>;

// Keys that share seven starting groups: probe sequences are long, and rebuilding in place has
// to make elements change places.
struct CrowdedHash {
    std::size_t operator()(int key) const noexcept { return static_cast<std::size_t>(key % 7); }
};

// `live` elements in a map that reserved room for them, the oldest replaced by a new one over and
// over: not one allocation after the first, and every element is there.
template <class Hasher>
void churn(int live, int replacements) {
    SCOPED_TRACE(live);
    CountingResource resource;
    {
        ResourceMap<int, Tracked, Hasher> map(&resource);
        map.reserve(static_cast<std::size_t>(live));
        const std::size_t capacity = map.capacity();
        for (int key = 0; key < live; ++key) {
            map.try_emplace(key, key);
        }
        for (int key = live; key < live + replacements; ++key) {
            ASSERT_EQ(map.erase(key - live), 1U);
            const auto [it, inserted] = map.try_emplace(key, key);
            ASSERT_TRUE(inserted);
            ASSERT_EQ(it->first, key); // the slot it was moved to by a rebuild
            ASSERT_EQ(it->second.value(), key);
        }
        EXPECT_EQ(resource.allocations, 1);
        EXPECT_EQ(map.capacity(), capacity);
        ASSERT_EQ(map.size(), static_cast<std::size_t>(live));
        for (int key = replacements; key < live + replacements; ++key) {
            const Tracked* const value = map.get(key);
            ASSERT_NE(value, nullptr) << key;
            ASSERT_EQ(value->value(), key);
        }
        EXPECT_EQ(std::distance(map.begin(), map.end()), live);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST_F(HashMapTest, NothingAllocatesWithinTheReservedSize) {
    // Around the limits of each capacity: 14 of 16 slots, 26 of 32, 51 of 64, 101 of 128.
    for (const int live : {1, 13, 14, 15, 25, 26, 27, 28, 50, 51, 52, 56, 100, 101, 102, 112}) {
        churn<Hash<int>>(live, 2000);
        churn<CrowdedHash>(live, 500);
    }
    churn<Hash<int>>(801, 20000); // the most that fit in 1024 slots
    churn<ConstantHash>(51, 500);
}

// Keys that name the group they start in: key / 1000.
struct GroupHash {
    using is_avalanching = void;
    std::size_t operator()(int key) const noexcept {
        return (static_cast<std::size_t>(key / 1000) << 7U) | static_cast<std::size_t>(key % 1000);
    }
};

// A rebuild in place can push an element out of a full group into the group of the new element,
// which then has to change places. The insert must still return the new element.
TEST_F(HashMapTest, InsertReturnsItsElementWhenARebuildDisplacesIt) {
    CountingResource resource;
    ResourceMap<int, int, GroupHash> map(&resource);
    map.reserve(101);
    ASSERT_EQ(map.capacity(), 128U); // 8 groups
    const auto fill = [&map](int group, int first, int count) {
        for (int i = first; i < first + count; ++i) {
            map.try_emplace(group * 1000 + i, 1);
        }
    };
    fill(5, 0, 16);
    fill(6, 0, 16);
    fill(5, 16, 1); // groups 5 and 6 are full: this one ends up in group 0
    fill(0, 0, 15);
    for (int group = 1; group <= 4; ++group) {
        fill(group, 0, 16);
    }
    for (int i = 0; i < 13; ++i) {
        ASSERT_EQ(map.erase(1000 + i), 1U); // tombstones: the next insert cleans them out
    }

    // The overflowed key goes home to group 5, one of 5 is pushed on to 6 and one of 6 to 7.
    const auto [it, inserted] = map.try_emplace(7000, 42);
    EXPECT_TRUE(inserted);
    EXPECT_EQ(it->first, 7000);
    EXPECT_EQ(it->second, 42);
    EXPECT_EQ(map.size(), 100U);
    for (const auto& [key, value] : map) {
        ASSERT_NE(map.get(key), nullptr) << key;
        ASSERT_EQ(value, key == 7000 ? 42 : 1) << key;
    }
    EXPECT_EQ(resource.allocations, 1);
}

// Most keys start in two of the eight groups, so rebuilds displace elements all the time.
struct SkewedHash {
    using is_avalanching = void;
    std::size_t operator()(std::uint64_t key) const noexcept {
        const std::uint64_t group = key % 8 < 3 ? 5 + (key % 2) : (key >> 3U) % 8;
        return static_cast<std::size_t>((group << 7U) | ((key >> 6U) & 0x7fU));
    }
};

TEST_F(HashMapTest, SubscriptWritesToItsOwnKeyUnderChurn) {
    HashMap<std::uint64_t, std::uint64_t, SkewedHash> map(100);
    Xoshiro256PlusPlus rng(29);
    std::vector<std::uint64_t> keys;
    for (int step = 0; step < 50000; ++step) {
        const std::uint64_t key = rng();
        map[key] = ~key;
        ASSERT_NE(map.get(key), nullptr) << step;
        ASSERT_EQ(*map.get(key), ~key) << step;
        if (keys.size() < 99) {
            keys.push_back(key);
        } else {
            std::uint64_t& victim = keys[static_cast<std::size_t>(uniform_below(rng, 99))];
            ASSERT_EQ(map.erase(victim), 1U);
            victim = key;
        }
    }
    EXPECT_EQ(map.capacity(), 128U);
    ASSERT_EQ(map.size(), keys.size());
    for (const std::uint64_t key : keys) {
        ASSERT_EQ(*map.get(key), ~key);
    }
}

TEST_F(HashMapTest, ArgumentMayReferToAnElementThatMovesInPlace) {
    CountingResource resource;
    ResourceMap<int, std::string, CrowdedHash> map(&resource);
    map.reserve(100);
    for (int key = 0; key < 100; ++key) {
        map.try_emplace(key, std::string(40, static_cast<char>('a' + key % 26)));
    }
    const std::string text = *map.get(99);
    for (int key = 100; key < 2000; ++key) {
        map.erase(key - 100); // key - 1 stays: the value of the new element is a copy of it
        ASSERT_EQ(map.try_emplace(key, *map.get(key - 1)).first->second, text);
    }
    EXPECT_EQ(resource.allocations, 1);
}

TEST_F(HashMapTest, ThrowingElementsAreRebuiltThroughANewBlock) {
    HashMap<int, ThrowingMoveTracked> map;
    map.reserve(50);
    const std::size_t capacity = map.capacity();
    int failures = 0;
    for (int key = 0; key < 2000; ++key) {
        const std::size_t before = map.size();
        ThrowingMoveTracked::counters.throw_after = key % 40; // some rebuilds fail halfway
        try {
            map.try_emplace(key, key);
        } catch (const std::runtime_error&) {
            ++failures;
            ASSERT_EQ(map.size(), before);
            ThrowingMoveTracked::counters.throw_after = -1;
            map.try_emplace(key, key);
        }
        ThrowingMoveTracked::counters.throw_after = -1;
        if (key >= 40) {
            ASSERT_EQ(map.erase(key - 40), 1U);
        }
        for (int present = (std::max)(0, key - 39); present <= key; ++present) {
            ASSERT_EQ(map.get(present)->value(), present);
        }
    }
    EXPECT_GT(failures, 0);
    EXPECT_EQ(map.capacity(), capacity);
}

TEST_F(HashMapTest, TheResourceTravelsWithTheMemory) {
    CountingResource left;
    CountingResource right;
    {
        ResourceMap<int, int> a({{1, 10}, {2, 20}}, &left);
        ResourceMap<int, int> b({{3, 30}}, &right);
        const int before = left.allocations + right.allocations;
        const int* const value = b.get(3);
        a = std::move(b);
        EXPECT_EQ(a.get(3), value);
        EXPECT_EQ(a.get_allocator().resource(), &right);
        EXPECT_EQ(left.bytes, 0);
        ResourceMap<int, int> c(&left);
        swap(a, c);
        EXPECT_EQ(a.get_allocator().resource(), &left);
        EXPECT_EQ(*c.get(3), 30);
        EXPECT_EQ(left.allocations + right.allocations, before);

        const ResourceMap<int, int> d = c.clone(&left);
        EXPECT_EQ(d, c);
        EXPECT_GT(left.bytes, 0);
        EXPECT_EQ(c.clone().get_allocator().resource(), &right);
        c.clear();
        c.shrink_to_fit();
        EXPECT_EQ(right.bytes, 0);
        EXPECT_EQ(c.get_allocator().resource(), &right); // still, without memory
        c[4] = 40;
        EXPECT_GT(right.bytes, 0);
    }
    EXPECT_EQ(left.bytes, 0);
    EXPECT_EQ(right.bytes, 0);
}

TEST_F(HashMapTest, OverAlignedElements) {
    struct alignas(64) Line {
        int values[16]; // fills the line
    };
    CountingResource resource;
    {
        ResourceMap<int, Line> map(&resource);
        HashMap<int, Line> plain;
        for (int i = 0; i < 200; ++i) {
            map.try_emplace(i, Line{{i}});
            plain.try_emplace(i, Line{{i}});
        }
        for (const auto& [key, line] : map) {
            ASSERT_EQ(reinterpret_cast<std::uintptr_t>(&line) % 64, 0U);
            ASSERT_EQ(line.values[0], key);
        }
        for (const auto& [key, line] : plain) {
            ASSERT_EQ(reinterpret_cast<std::uintptr_t>(&line) % 64, 0U);
        }
    }
    EXPECT_EQ(resource.bytes, 0);
}

// Random operations below the reserved size, against std::unordered_map: in-place rebuilds at
// every load, one block for the whole run.
TEST_F(HashMapTest, MatchesStdUnorderedMapWithoutAllocating) {
    CountingResource resource;
    ResourceMap<std::uint32_t, std::string> map(&resource);
    map.reserve(400);
    std::unordered_map<std::uint32_t, std::string> model;
    Xoshiro256PlusPlus rng(23);
    for (int step = 0; step < 100000; ++step) {
        const auto key = static_cast<std::uint32_t>(uniform_below(rng, 100000));
        if (model.size() < 400 && bernoulli(rng, 0.6)) {
            const std::string value = std::to_string(key);
            ASSERT_EQ(map.try_emplace(key, value).second, model.try_emplace(key, value).second);
        } else if (!model.empty()) {
            const std::uint32_t victim = model.begin()->first;
            ASSERT_EQ(map.erase(victim), model.erase(victim));
        }
        if (step % 1000 == 0) {
            ASSERT_EQ(map.size(), model.size());
            for (const auto& [present, value] : model) {
                ASSERT_NE(map.get(present), nullptr);
                ASSERT_EQ(*map.get(present), value);
            }
        }
    }
    EXPECT_EQ(resource.allocations, 1);
}

TEST(HashSetTest, AllocatorAndClone) {
    CountingResource resource;
    {
        using Set = HashSet<int, Hash<int>, std::equal_to<>, PmrAllocator<int>>;
        Set set(&resource);
        set.reserve(100);
        for (int i = 0; i < 10000; ++i) {
            set.insert(i);
            if (i >= 99) {
                set.erase(i - 99);
            }
        }
        EXPECT_EQ(resource.allocations, 1);
        const Set copy = set.clone();
        EXPECT_EQ(copy, set);
        EXPECT_EQ(resource.allocations, 2);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST(HashSetTest, InsertFindErase) {
    HashSet<std::string> set{"a", "b"};
    EXPECT_EQ(set.size(), 2U);
    EXPECT_TRUE(set.insert("c").second);
    EXPECT_FALSE(set.insert(std::string("a")).second);
    EXPECT_FALSE(set.insert(std::string_view("b")).second);
    EXPECT_TRUE(set.emplace(std::size_t{3}, 'z').second);
    EXPECT_TRUE(set.contains("zzz"));
    EXPECT_TRUE(set.contains(std::string_view("a")));
    EXPECT_EQ(*set.find("c"), "c");
    EXPECT_EQ(set.erase("a"), 1U);
    EXPECT_EQ(set.erase(std::string_view("a")), 0U);
    set.erase(set.find("b"));
    EXPECT_EQ(set, (HashSet<std::string>{"c", "zzz"}));
    EXPECT_EQ(erase_if(set, [](const std::string& s) { return s.size() == 3; }), 1U);
    EXPECT_EQ(set.size(), 1U);
}

TEST(HashSetTest, MatchesStdUnorderedSet) {
    HashSet<std::uint64_t> set;
    std::unordered_set<std::uint64_t> model;
    Xoshiro256PlusPlus rng(5);
    for (int step = 0; step < 100000; ++step) {
        const std::uint64_t key = uniform_below(rng, 2000);
        if (bernoulli(rng, 0.6)) {
            ASSERT_EQ(set.insert(key).second, model.insert(key).second);
        } else {
            ASSERT_EQ(set.erase(key), model.erase(key));
        }
    }
    EXPECT_EQ(set.size(), model.size());
    for (const std::uint64_t key : set) {
        EXPECT_TRUE(model.contains(key));
    }
}

TEST(HashMapDeathTest, SizeOverflowIsChecked) {
    HashMap<int, int> map;
    EXPECT_DEATH_IF_SUPPORTED(map.reserve(map.max_size() + 1), "exceed max_size");
}

} // namespace
} // namespace degitx
