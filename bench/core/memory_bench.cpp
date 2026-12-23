// The arenas vs std::pmr::monotonic_buffer_resource vs the global heap, on the arena use
// case: build a short-lived structure of many small allocations, drop it, repeat.

#include <degitx/core/arena.hpp>
#include <degitx/core/block_pool.hpp>
#include <degitx/core/offset_allocator.hpp>
#include <degitx/core/random.hpp>
#include <degitx/core/virtual_arena.hpp>

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int kStrings = 64;

void build(std::pmr::memory_resource* resource) {
    std::pmr::vector<std::pmr::string> parts(resource);
    for (int i = 0; i < kStrings; ++i) {
        parts.emplace_back("a value long enough to need its own allocation"); // uses `resource`
    }
    benchmark::DoNotOptimize(parts.data());
}

void BM_Build_Heap(benchmark::State& state) {
    for (auto _ : state) {
        build(std::pmr::new_delete_resource());
    }
    state.SetItemsProcessed(state.iterations() * kStrings);
}
BENCHMARK(BM_Build_Heap);

void BM_Build_StdMonotonic(benchmark::State& state) {
    std::pmr::monotonic_buffer_resource resource(4096);
    for (auto _ : state) {
        build(&resource);
        resource.release(); // returns the blocks to the heap every time
    }
    state.SetItemsProcessed(state.iterations() * kStrings);
}
BENCHMARK(BM_Build_StdMonotonic);

void BM_Build_MonotonicArena(benchmark::State& state) {
    degitx::MonotonicArena arena(4096);
    for (auto _ : state) {
        const degitx::ArenaScope scope(arena); // keeps the blocks
        build(&arena);
    }
    state.SetItemsProcessed(state.iterations() * kStrings);
}
BENCHMARK(BM_Build_MonotonicArena);

void BM_Build_VirtualArena(benchmark::State& state) {
    degitx::VirtualArena arena(std::size_t{16} << 20U);
    for (auto _ : state) {
        const degitx::ArenaScope scope(arena);
        build(&arena);
    }
    state.SetItemsProcessed(state.iterations() * kStrings);
}
BENCHMARK(BM_Build_VirtualArena);

template <class Arena>
void BM_ArenaAllocate(benchmark::State& state) {
    Arena arena(std::size_t{1} << 20U);
    int count = 0;
    for (auto _ : state) {
        benchmark::DoNotOptimize(arena.allocate(32, 8));
        if (++count == 4096) {
            arena.reset();
            count = 0;
        }
    }
}
BENCHMARK(BM_ArenaAllocate<degitx::MonotonicArena>);
BENCHMARK(BM_ArenaAllocate<degitx::VirtualArena>);

// --- BlockPool: 1000 live blocks, a random one replaced each time ------------------------------

template <class Resource>
void replace_blocks(benchmark::State& state, Resource& resource) {
    constexpr std::size_t kSize = 64;
    std::vector<void*> live(1000);
    for (void*& block : live) {
        block = resource.allocate(kSize, 16);
    }
    std::vector<std::size_t> order(4096);
    degitx::Xoshiro256PlusPlus rng(5);
    for (std::size_t& index : order) {
        index = static_cast<std::size_t>(degitx::uniform_below(rng, live.size()));
    }
    std::size_t i = 0;
    for (auto _ : state) {
        void*& block = live[order[i++ % order.size()]];
        resource.deallocate(block, kSize, 16);
        block = resource.allocate(kSize, 16);
        *static_cast<int*>(block) = 1;
    }
    for (void* const block : live) {
        resource.deallocate(block, kSize, 16);
    }
}

void BM_Replace_Heap(benchmark::State& state) {
    replace_blocks(state, *std::pmr::new_delete_resource());
}
BENCHMARK(BM_Replace_Heap);

void BM_Replace_StdPool(benchmark::State& state) {
    std::pmr::unsynchronized_pool_resource pool;
    replace_blocks(state, pool);
}
BENCHMARK(BM_Replace_StdPool);

void BM_Replace_BlockPool(benchmark::State& state) {
    degitx::BlockPool pool({.block_size = 64});
    replace_blocks(state, pool);
}
BENCHMARK(BM_Replace_BlockPool);

// --- OffsetAllocator: `n` live ranges, a random one replaced each time --------------------------

void BM_RangeReplace(benchmark::State& state) {
    const auto count = static_cast<std::size_t>(state.range(0));
    degitx::OffsetAllocator ranges(count * 100);
    ranges.reserve(count + 1);
    degitx::Xoshiro256PlusPlus rng(6);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t size = 1 + degitx::uniform_below(rng, 100);
        live.emplace_back(ranges.allocate(size).value_or(0), size);
    }
    for (auto _ : state) {
        auto& [offset, size] = live[static_cast<std::size_t>(degitx::uniform_below(rng, count))];
        ranges.deallocate(offset, size);
        size = 1 + degitx::uniform_below(rng, 100);
        if (const std::optional<std::uint64_t> found = ranges.allocate(size)) {
            offset = *found;
        } else {
            size = 0;
        }
    }
}
BENCHMARK(BM_RangeReplace)->Arg(100)->Arg(1000);

} // namespace
