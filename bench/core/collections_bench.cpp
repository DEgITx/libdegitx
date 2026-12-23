// SlotMap, BitSet, IntervalSet, LruCache, ExpiringMap and the estimators (ADR 0022), each
// against what code writes without them: a std::unordered_map keyed by id, std::vector<bool>,
// a std::map of ranges.

#include <degitx/core/bit_set.hpp>
#include <degitx/core/expiring_map.hpp>
#include <degitx/core/hash.hpp>
#include <degitx/core/interval_set.hpp>
#include <degitx/core/lru_cache.hpp>
#include <degitx/core/random.hpp>
#include <degitx/core/rate_meter.hpp>
#include <degitx/core/slot_map.hpp>
#include <degitx/core/windowed_filter.hpp>

#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace {

struct Connection {
    std::uint64_t bytes = 0;
    std::uint32_t state = 0;
};

// --- SlotMap against an id-keyed unordered_map ------------------------------------------------

void BM_SlotMapLookup(benchmark::State& state) {
    degitx::SlotMap<Connection> map;
    std::vector<degitx::SlotMap<Connection>::Key> keys;
    for (int i = 0; i < state.range(0); ++i) {
        keys.push_back(map.emplace());
    }
    degitx::Xoshiro256PlusPlus rng(1);
    std::shuffle(keys.begin(), keys.end(), rng);
    std::size_t i = 0;
    for (auto _ : state) {
        map.get(keys[i])->bytes += 1;
        i = i + 1 == keys.size() ? 0 : i + 1;
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_SlotMapLookup)->Arg(1000)->Arg(100000);

void BM_IdMapLookup(benchmark::State& state) {
    std::unordered_map<std::uint64_t, Connection, degitx::Hash<std::uint64_t>> map;
    std::vector<std::uint64_t> keys;
    for (std::uint64_t id = 0; id < static_cast<std::uint64_t>(state.range(0)); ++id) {
        map[id];
        keys.push_back(id);
    }
    degitx::Xoshiro256PlusPlus rng(1);
    std::shuffle(keys.begin(), keys.end(), rng);
    std::size_t i = 0;
    for (auto _ : state) {
        map.find(keys[i])->second.bytes += 1;
        i = i + 1 == keys.size() ? 0 : i + 1;
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IdMapLookup)->Arg(1000)->Arg(100000);

void BM_SlotMapChurn(benchmark::State& state) {
    degitx::SlotMap<Connection> map;
    std::vector<degitx::SlotMap<Connection>::Key> live;
    for (int i = 0; i < 1000; ++i) {
        live.push_back(map.emplace());
    }
    std::size_t oldest = 0;
    for (auto _ : state) {
        map.erase(live[oldest]);
        live[oldest] = map.emplace();
        oldest = oldest + 1 == live.size() ? 0 : oldest + 1;
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_SlotMapChurn);

// Growing from nothing, as a table of connections does while a server fills up.
void BM_SlotMapGrow(benchmark::State& state) {
    for (auto _ : state) {
        degitx::SlotMap<Connection> map;
        for (int i = 0; i < state.range(0); ++i) {
            benchmark::DoNotOptimize(map.emplace());
        }
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_SlotMapGrow)->Arg(10)->Arg(10000);

// Every live object, with a quarter of the slots free.
void BM_SlotMapIterate(benchmark::State& state) {
    degitx::SlotMap<Connection> map;
    std::vector<degitx::SlotMap<Connection>::Key> keys;
    for (int i = 0; i < 1000; ++i) {
        keys.push_back(map.emplace());
    }
    degitx::Xoshiro256PlusPlus rng(1);
    std::shuffle(keys.begin(), keys.end(), rng);
    for (std::size_t i = 0; i < 250; ++i) {
        map.erase(keys[i]);
    }
    for (auto _ : state) {
        std::uint64_t sum = 0;
        for (const Connection& connection : map) {
            sum += connection.bytes + 1;
        }
        benchmark::DoNotOptimize(sum);
    }
    state.SetItemsProcessed(state.iterations() * 750);
}
BENCHMARK(BM_SlotMapIterate);

void BM_IdMapChurn(benchmark::State& state) {
    std::unordered_map<std::uint64_t, Connection, degitx::Hash<std::uint64_t>> map;
    std::vector<std::uint64_t> live;
    std::uint64_t next_id = 0;
    for (int i = 0; i < 1000; ++i) {
        map[next_id];
        live.push_back(next_id++);
    }
    std::size_t oldest = 0;
    for (auto _ : state) {
        map.erase(live[oldest]);
        map[next_id];
        live[oldest] = next_id++;
        oldest = oldest + 1 == live.size() ? 0 : oldest + 1;
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_IdMapChurn);

// --- BitSet against std::vector<bool> (a 100k-piece torrent) -----------------------------------

constexpr std::size_t kPieces = 100000;

template <class Bits>
Bits make_pieces(double density) {
    Bits bits(kPieces);
    degitx::Xoshiro256PlusPlus rng(2);
    for (std::size_t i = 0; i < kPieces; ++i) {
        if (degitx::bernoulli(rng, density)) {
            if constexpr (std::is_same_v<Bits, degitx::BitSet>) {
                bits.set(i);
            } else {
                bits[i] = true;
            }
        }
    }
    return bits;
}

void BM_BitSetCount(benchmark::State& state) {
    const auto bits = make_pieces<degitx::BitSet>(0.5);
    for (auto _ : state) {
        benchmark::DoNotOptimize(bits.count());
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kPieces));
}
BENCHMARK(BM_BitSetCount);

void BM_VectorBoolCount(benchmark::State& state) {
    const auto bits = make_pieces<std::vector<bool>>(0.5);
    for (auto _ : state) {
        benchmark::DoNotOptimize(std::count(bits.begin(), bits.end(), true));
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kPieces));
}
BENCHMARK(BM_VectorBoolCount);

// Visiting the pieces a peer has (sparse: 1%).
void BM_BitSetForEachSet(benchmark::State& state) {
    const auto bits = make_pieces<degitx::BitSet>(0.01);
    for (auto _ : state) {
        std::size_t sum = 0;
        bits.for_each_set([&sum](std::size_t i) { sum += i; });
        benchmark::DoNotOptimize(sum);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kPieces));
}
BENCHMARK(BM_BitSetForEachSet);

void BM_VectorBoolForEachSet(benchmark::State& state) {
    const auto bits = make_pieces<std::vector<bool>>(0.01);
    for (auto _ : state) {
        std::size_t sum = 0;
        for (std::size_t i = 0; i < bits.size(); ++i) {
            if (bits[i]) {
                sum += i;
            }
        }
        benchmark::DoNotOptimize(sum);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kPieces));
}
BENCHMARK(BM_VectorBoolForEachSet);

void BM_BitSetToWire(benchmark::State& state) {
    const auto bits = make_pieces<degitx::BitSet>(0.5);
    std::vector<std::byte> wire(bits.byte_size());
    for (auto _ : state) {
        bits.write_bytes(wire, degitx::BitOrder::msb_first);
        benchmark::DoNotOptimize(wire.data());
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(wire.size()));
}
BENCHMARK(BM_BitSetToWire);

void BM_BitSetFromWire(benchmark::State& state) {
    const auto wire = make_pieces<degitx::BitSet>(0.5).to_bytes(degitx::BitOrder::msb_first);
    for (auto _ : state) {
        auto bits = degitx::BitSet::from_bytes(wire, kPieces, degitx::BitOrder::msb_first);
        benchmark::DoNotOptimize(bits);
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(wire.size()));
}
BENCHMARK(BM_BitSetFromWire);

// --- IntervalSet: reassembling a stream from chunks that arrive out of order -------------------

std::vector<std::uint64_t> shuffled_chunks(std::size_t count) {
    std::vector<std::uint64_t> order(count);
    for (std::size_t i = 0; i < count; ++i) {
        order[i] = i;
    }
    // Mostly in order with local reordering, as packets arrive.
    degitx::Xoshiro256PlusPlus rng(3);
    for (std::size_t i = 0; i + 8 < count; i += 8) {
        std::shuffle(order.begin() + static_cast<std::ptrdiff_t>(i),
                     order.begin() + static_cast<std::ptrdiff_t>(i + 8), rng);
    }
    return order;
}

void BM_IntervalSetReassemble(benchmark::State& state) {
    const auto order = shuffled_chunks(10000);
    for (auto _ : state) {
        degitx::IntervalSet<std::uint64_t> received;
        for (const std::uint64_t chunk : order) {
            received.insert(chunk * 1200, chunk * 1200 + 1200);
        }
        benchmark::DoNotOptimize(received.size());
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(order.size()));
}
BENCHMARK(BM_IntervalSetReassemble);

// The same with a std::map of begin -> end, merging neighbours.
void BM_MapRangesReassemble(benchmark::State& state) {
    const auto order = shuffled_chunks(10000);
    for (auto _ : state) {
        std::map<std::uint64_t, std::uint64_t> received;
        for (const std::uint64_t chunk : order) {
            std::uint64_t begin = chunk * 1200;
            std::uint64_t end = begin + 1200;
            auto it = received.upper_bound(begin);
            if (it != received.begin() && std::prev(it)->second >= begin) {
                --it;
                begin = it->first;
                end = (std::max)(end, it->second);
                it = received.erase(it);
            }
            while (it != received.end() && it->first <= end) {
                end = (std::max)(end, it->second);
                it = received.erase(it);
            }
            received.emplace(begin, end);
        }
        benchmark::DoNotOptimize(received.size());
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(order.size()));
}
BENCHMARK(BM_MapRangesReassemble);

// --- LruCache and ExpiringMap -----------------------------------------------------------------

void BM_LruCacheGetPut(benchmark::State& state) {
    degitx::LruCache<std::uint64_t, std::uint64_t> cache(10000);
    degitx::Xoshiro256PlusPlus rng(4);
    std::vector<std::uint64_t> keys(1 << 16);
    for (auto& key : keys) {
        key = degitx::uniform_below(rng, 20000); // about half the keys fit
    }
    std::size_t i = 0;
    for (auto _ : state) {
        const std::uint64_t key = keys[i];
        if (const std::uint64_t* value = cache.get(key)) {
            std::uint64_t copy = *value;
            benchmark::DoNotOptimize(copy);
        } else {
            cache.put(key, key);
        }
        i = (i + 1) & 0xffff;
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_LruCacheGetPut);

void BM_ExpiringMapInsertExpire(benchmark::State& state) {
    degitx::ExpiringMap<std::uint64_t, std::uint64_t, std::uint64_t> map;
    std::uint64_t now = 0;
    for (auto _ : state) {
        ++now;
        map.insert_or_assign(now * 2654435761U, now, now + 1000); // 1000 live entries
        if ((now & 63) == 0) {
            benchmark::DoNotOptimize(map.expire(now));
        }
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ExpiringMapInsertExpire);

// --- Estimators -------------------------------------------------------------------------------

void BM_RateMeterAdd(benchmark::State& state) {
    degitx::RateMeter meter;
    auto now = std::chrono::steady_clock::time_point{};
    for (auto _ : state) {
        now += std::chrono::microseconds(50);
        meter.add(1200, now);
    }
    benchmark::DoNotOptimize(meter.rate(now));
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_RateMeterAdd);

void BM_WindowedMaxUpdate(benchmark::State& state) {
    degitx::WindowedMax<std::uint64_t, std::uint64_t> filter(10);
    degitx::Xoshiro256PlusPlus rng(5);
    std::uint64_t round = 0;
    for (auto _ : state) {
        filter.update(rng() & 0xffff, ++round / 8);
        std::uint64_t best = filter.best();
        benchmark::DoNotOptimize(best);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_WindowedMaxUpdate);

} // namespace
