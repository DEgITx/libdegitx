#include <degitx/core/expiring_map.hpp>
#include <degitx/core/random.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace degitx {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
const Clock::time_point kStart{};

TEST(ExpiringMapTest, EntriesExpireAtTheirDeadline) {
    ExpiringMap<std::string, int> map;
    map.insert_or_assign("a", 1, kStart + 10s);
    map.insert_or_assign(std::string("b"), 2, kStart + 20s);
    EXPECT_EQ(*map.find("a", kStart + 9s), 1);
    EXPECT_EQ(map.find("a", kStart + 10s), nullptr); // expires_at itself is expired
    EXPECT_TRUE(map.contains(std::string_view("b"), kStart + 10s));
    EXPECT_EQ(map.size(), 2U); // until expire() removes it
    EXPECT_EQ(map.next_expiry(), kStart + 10s);

    std::vector<std::pair<std::string, int>> expired;
    EXPECT_EQ(map.expire(kStart + 15s,
                         [&](std::string&& key, int&& value) { expired.emplace_back(key, value); }),
              1U);
    EXPECT_EQ(expired, (std::vector<std::pair<std::string, int>>{{"a", 1}}));
    EXPECT_EQ(map.size(), 1U);
    EXPECT_EQ(map.next_expiry(), kStart + 20s);
    EXPECT_EQ(map.expire(kStart + 20s), 1U);
    EXPECT_TRUE(map.empty());
    EXPECT_FALSE(map.next_expiry().has_value());
}

TEST(ExpiringMapTest, ReassignMovesTheDeadline) {
    ExpiringMap<int, int> map;
    map.insert_or_assign(1, 10, kStart + 10s);
    map.insert_or_assign(1, 11, kStart + 30s); // later deadline: the old heap item is stale
    EXPECT_EQ(map.expiry(1), kStart + 30s);
    EXPECT_EQ(map.expire(kStart + 20s), 0U);
    EXPECT_EQ(*map.find(1, kStart + 20s), 11);
    EXPECT_EQ(map.next_expiry(), kStart + 30s);
    map.insert_or_assign(1, 12, kStart + 5s); // earlier deadline
    EXPECT_EQ(map.expire(kStart + 6s), 1U);
    EXPECT_FALSE(map.expiry(1).has_value());
}

TEST(ExpiringMapTest, EraseLeavesNoGhost) {
    ExpiringMap<int, int> map;
    map.insert_or_assign(1, 10, kStart + 10s);
    EXPECT_TRUE(map.erase(1));
    EXPECT_FALSE(map.erase(1));
    map.insert_or_assign(1, 20, kStart + 50s); // the stale item at 10 s must not remove it
    EXPECT_EQ(map.expire(kStart + 20s), 0U);
    EXPECT_EQ(*map.find(1, kStart + 20s), 20);
    int visited = 0;
    map.for_each([&](const int& key, int& value, Clock::time_point at) {
        EXPECT_EQ(key, 1);
        EXPECT_EQ(value, 20);
        EXPECT_EQ(at, kStart + 50s);
        ++visited;
    });
    EXPECT_EQ(visited, 1);
    map.clear();
    EXPECT_TRUE(map.empty());
    EXPECT_FALSE(map.next_expiry().has_value());
}

// Repeatedly refreshing one key must not grow the heap without bound.
TEST(ExpiringMapTest, RefreshingKeepsTheHeapBounded) {
    ExpiringMap<int, int> map;
    for (int i = 0; i < 100000; ++i) {
        map.insert_or_assign(i % 10, i, kStart + std::chrono::seconds(i));
    }
    EXPECT_EQ(map.size(), 10U);
    // Everything but the last ten deadlines is stale; expiring up to the last removes all.
    EXPECT_EQ(map.expire(kStart + 100000s), 10U);
    EXPECT_TRUE(map.empty());
}

// Most keys start in two groups of the table, so its rebuilds in place displace elements.
struct SkewedHash {
    using is_avalanching = void;
    std::size_t operator()(std::uint64_t key) const noexcept {
        const std::uint64_t group = key % 8 < 3 ? 5 + (key % 2) : (key >> 3U) % 8;
        return static_cast<std::size_t>((group << 7U) | ((key >> 6U) & 0x7fU));
    }
};

// The deadline has to be filed under the key just inserted, wherever a rebuild of the table puts
// the entry: under another key, the entry would never expire.
TEST(ExpiringMapTest, EveryEntryExpiresUnderChurn) {
    ExpiringMap<std::uint64_t, std::uint64_t, std::uint64_t, SkewedHash> map;
    Xoshiro256PlusPlus rng(31);
    constexpr std::uint64_t kLifetime = 99;
    std::uint64_t now = 0;
    for (; now < 50000; ++now) {
        map.expire(now);
        const std::uint64_t key = rng();
        ASSERT_EQ(map.insert_or_assign(key, key, now + kLifetime), key) << now;
        ASSERT_LE(map.size(), kLifetime) << now;
    }
    map.expire(now + kLifetime);
    EXPECT_TRUE(map.empty());
}

TEST(ExpiringMapTest, MatchesAModelUnderRandomOperations) {
    ExpiringMap<int, int, std::uint64_t> map; // integer time works too
    std::unordered_map<int, std::pair<int, std::uint64_t>> model;
    Xoshiro256PlusPlus rng(17);
    std::uint64_t now = 0;
    for (int step = 0; step < 50000; ++step) {
        now += uniform_below(rng, 3);
        const auto key = static_cast<int>(uniform_below(rng, 200));
        switch (uniform_below(rng, 4)) {
        case 0:
        case 1: {
            const std::uint64_t at = now + 1 + uniform_below(rng, 100);
            map.insert_or_assign(key, step, at);
            model[key] = {step, at};
            break;
        }
        case 2:
            ASSERT_EQ(map.erase(key), model.erase(key) == 1);
            break;
        default: {
            std::size_t expected = 0;
            for (auto it = model.begin(); it != model.end();) {
                if (it->second.second <= now) {
                    it = model.erase(it);
                    ++expected;
                } else {
                    ++it;
                }
            }
            ASSERT_EQ(map.expire(now), expected);
        }
        }
        const int* found = map.find(key, now);
        const auto it = model.find(key);
        const bool live = it != model.end() && now < it->second.second;
        ASSERT_EQ(found != nullptr, live);
        if (live) {
            ASSERT_EQ(*found, it->second.first);
        }
        ASSERT_EQ(map.size(), model.size());
        if (const auto next = map.next_expiry()) {
            std::uint64_t earliest = ~std::uint64_t{0};
            for (const auto& [k, entry] : model) {
                earliest = (std::min)(earliest, entry.second);
            }
            ASSERT_EQ(*next, earliest);
        } else {
            ASSERT_TRUE(model.empty());
        }
    }
}

} // namespace
} // namespace degitx
