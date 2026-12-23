// HashMap / HashSet against std::unordered_map / std::unordered_set (ADR 0022): integer keys
// (librats' peer and socket tables), string keys (indexes by URL or name), lookups that hit and
// miss, insert/erase churn and iteration. Both use degitx::Hash, so the table is what differs.

#include <degitx/core/hash.hpp>
#include <degitx/core/hash_map.hpp>
#include <degitx/core/hash_set.hpp>
#include <degitx/core/random.hpp>

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using StdIntMap = std::unordered_map<std::uint64_t, std::uint64_t, degitx::Hash<std::uint64_t>>;
using OurIntMap = degitx::HashMap<std::uint64_t, std::uint64_t>;
using StdStringMap =
    std::unordered_map<std::string, std::uint64_t, degitx::TransparentHash, std::equal_to<>>;
using OurStringMap = degitx::HashMap<std::string, std::uint64_t>;

std::vector<std::uint64_t> random_keys(std::size_t count, std::uint64_t seed) {
    degitx::Xoshiro256PlusPlus rng(seed);
    std::vector<std::uint64_t> keys(count);
    for (auto& key : keys) {
        key = rng();
    }
    return keys;
}

std::vector<std::string> string_keys(std::size_t count, std::uint64_t seed) {
    degitx::Xoshiro256PlusPlus rng(seed);
    std::vector<std::string> keys;
    keys.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        // URL-like keys of 30-60 bytes: longer than any small-string buffer.
        keys.push_back("https://example.org/feed/" + std::to_string(rng()) + "/item");
    }
    return keys;
}

// --- Integer keys ---------------------------------------------------------------------------

template <class Map>
void BM_IntInsert(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 1);
    for (auto _ : state) {
        Map map;
        for (const std::uint64_t key : keys) {
            map[key] = key;
        }
        benchmark::DoNotOptimize(map.size());
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_IntInsert<StdIntMap>)->Arg(1000)->Arg(100000);
BENCHMARK(BM_IntInsert<OurIntMap>)->Arg(1000)->Arg(100000);

template <class Map>
void BM_IntLookupHit(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 2);
    Map map;
    for (const std::uint64_t key : keys) {
        map[key] = key;
    }
    std::size_t i = 0;
    std::uint64_t sum = 0;
    for (auto _ : state) {
        sum += map.find(keys[i])->second;
        i = i + 1 == keys.size() ? 0 : i + 1;
    }
    benchmark::DoNotOptimize(sum);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IntLookupHit<StdIntMap>)->Arg(1000)->Arg(1000000);
BENCHMARK(BM_IntLookupHit<OurIntMap>)->Arg(1000)->Arg(1000000);

// Lookups in an order unrelated to insertion. In BM_IntLookupHit the keys come in insertion
// order, which is also the order of std's nodes in memory: in a large table the prefetcher then
// hides std's node misses, which a real lookup pattern does not.
template <class Map>
void BM_IntLookupHitShuffled(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 2);
    Map map;
    for (const std::uint64_t key : keys) {
        map[key] = key;
    }
    auto order = keys;
    std::shuffle(order.begin(), order.end(), degitx::Xoshiro256PlusPlus(12));
    std::size_t i = 0;
    std::uint64_t sum = 0;
    for (auto _ : state) {
        sum += map.find(order[i])->second;
        i = i + 1 == order.size() ? 0 : i + 1;
    }
    benchmark::DoNotOptimize(sum);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IntLookupHitShuffled<StdIntMap>)->Arg(1000)->Arg(1000000);
BENCHMARK(BM_IntLookupHitShuffled<OurIntMap>)->Arg(1000)->Arg(1000000);

// Lookups in an order the branch predictor cannot learn. The benchmarks above go through the same
// 1000 keys over and over, and the CPU remembers which bucket or probe each one takes: a table with
// a branch per slot looks faster there than it is (ADR 0026).
template <class Map>
void BM_IntLookupHitRandom(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 2);
    Map map;
    for (const std::uint64_t key : keys) {
        map[key] = key;
    }
    degitx::Xoshiro256PlusPlus rng(13);
    std::vector<std::uint64_t> order(1 << 16);
    for (auto& key : order) {
        key = keys[static_cast<std::size_t>(degitx::uniform_below(rng, keys.size()))];
    }
    std::size_t i = 0;
    std::uint64_t sum = 0;
    for (auto _ : state) {
        sum += map.find(order[i])->second;
        i = (i + 1) & 0xffff;
    }
    benchmark::DoNotOptimize(sum);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IntLookupHitRandom<StdIntMap>)->Arg(14)->Arg(1000)->Arg(100000);
BENCHMARK(BM_IntLookupHitRandom<OurIntMap>)->Arg(14)->Arg(1000)->Arg(100000);

std::uint64_t* value_of(StdIntMap& map, std::uint64_t key) {
    const auto it = map.find(key);
    return it == map.end() ? nullptr : &it->second;
}
std::uint64_t* value_of(OurIntMap& map, std::uint64_t key) {
    return map.get(key);
}

// Each key comes out of the lookup before it: the latency of a lookup, not the throughput.
template <class Map>
void BM_IntLookupChained(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 2);
    Map map;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        map[keys[i]] = keys[(i + 1) % keys.size()];
    }
    std::uint64_t key = keys[0];
    for (auto _ : state) {
        key = *value_of(map, key);
    }
    benchmark::DoNotOptimize(key);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IntLookupChained<StdIntMap>)->Arg(1000);
BENCHMARK(BM_IntLookupChained<OurIntMap>)->Arg(1000);

template <class Map>
void BM_IntLookupMiss(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 3);
    const auto absent = random_keys(4096, 4);
    Map map;
    for (const std::uint64_t key : keys) {
        map[key] = key;
    }
    std::size_t i = 0;
    std::size_t found = 0;
    for (auto _ : state) {
        found += map.count(absent[i]);
        i = (i + 1) & 4095;
    }
    benchmark::DoNotOptimize(found);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IntLookupMiss<StdIntMap>)->Arg(1000)->Arg(1000000);
BENCHMARK(BM_IntLookupMiss<OurIntMap>)->Arg(1000)->Arg(1000000);

// A table of fixed size with insert/erase churn: connections coming and going.
template <class Map>
void BM_IntChurn(benchmark::State& state) {
    const auto keys = random_keys(1 << 16, 5);
    Map map;
    const auto live = static_cast<std::size_t>(state.range(0));
    for (std::size_t i = 0; i < live; ++i) {
        map[keys[i]] = i;
    }
    std::size_t next = live;
    std::size_t oldest = 0;
    for (auto _ : state) {
        map.erase(keys[oldest]);
        map[keys[next]] = next;
        oldest = (oldest + 1) & 0xffff;
        next = (next + 1) & 0xffff;
    }
    benchmark::DoNotOptimize(map.size());
    state.SetItemsProcessed(state.iterations());
}
// 768 and 12288 are 3/4 of our slots: tombstones are cleaned out often.
BENCHMARK(BM_IntChurn<StdIntMap>)->Arg(768)->Arg(1000)->Arg(12288)->Arg(30000);
BENCHMARK(BM_IntChurn<OurIntMap>)->Arg(768)->Arg(1000)->Arg(12288)->Arg(30000);

template <class Map>
void BM_IntIterate(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 6);
    Map map;
    for (const std::uint64_t key : keys) {
        map[key] = key;
    }
    for (auto _ : state) {
        std::uint64_t sum = 0;
        for (const auto& [key, value] : map) {
            sum += value;
        }
        benchmark::DoNotOptimize(sum);
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_IntIterate<StdIntMap>)->Arg(100000);
BENCHMARK(BM_IntIterate<OurIntMap>)->Arg(100000);

// --- String keys ----------------------------------------------------------------------------

template <class Map>
void BM_StringInsert(benchmark::State& state) {
    const auto keys = string_keys(static_cast<std::size_t>(state.range(0)), 7);
    for (auto _ : state) {
        Map map;
        for (const std::string& key : keys) {
            map.try_emplace(key, 1);
        }
        benchmark::DoNotOptimize(map.size());
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_StringInsert<StdStringMap>)->Arg(10000);
BENCHMARK(BM_StringInsert<OurStringMap>)->Arg(10000);

// Lookup by std::string_view: heterogeneous on both sides, no temporary string.
template <class Map>
void BM_StringLookupHit(benchmark::State& state) {
    const auto keys = string_keys(static_cast<std::size_t>(state.range(0)), 8);
    Map map;
    for (const std::string& key : keys) {
        map.try_emplace(key, key.size());
    }
    std::size_t i = 0;
    std::uint64_t sum = 0;
    for (auto _ : state) {
        sum += map.find(std::string_view(keys[i]))->second;
        i = i + 1 == keys.size() ? 0 : i + 1;
    }
    benchmark::DoNotOptimize(sum);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_StringLookupHit<StdStringMap>)->Arg(1000)->Arg(100000);
BENCHMARK(BM_StringLookupHit<OurStringMap>)->Arg(1000)->Arg(100000);

template <class Map>
void BM_StringLookupMiss(benchmark::State& state) {
    const auto keys = string_keys(static_cast<std::size_t>(state.range(0)), 9);
    const auto absent = string_keys(1024, 10);
    Map map;
    for (const std::string& key : keys) {
        map.try_emplace(key, 1);
    }
    std::size_t i = 0;
    std::size_t found = 0;
    for (auto _ : state) {
        found += map.count(std::string_view(absent[i]));
        i = (i + 1) & 1023;
    }
    benchmark::DoNotOptimize(found);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_StringLookupMiss<StdStringMap>)->Arg(100000);
BENCHMARK(BM_StringLookupMiss<OurStringMap>)->Arg(100000);

// --- Sets -----------------------------------------------------------------------------------

template <class Set>
void BM_SetInsertContains(benchmark::State& state) {
    const auto keys = random_keys(static_cast<std::size_t>(state.range(0)), 11);
    for (auto _ : state) {
        Set set;
        std::size_t hits = 0;
        for (const std::uint64_t key : keys) {
            set.insert(key);
            hits += set.count(key ^ 1);
        }
        benchmark::DoNotOptimize(hits);
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_SetInsertContains<std::unordered_set<std::uint64_t, degitx::Hash<std::uint64_t>>>)
    ->Arg(10000);
BENCHMARK(BM_SetInsertContains<degitx::HashSet<std::uint64_t>>)->Arg(10000);

} // namespace
