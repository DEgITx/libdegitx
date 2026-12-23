// Array vs std::vector; InplaceFunction / FunctionRef vs std::function.

#include <degitx/core/array.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/function_ref.hpp>
#include <degitx/core/inplace_function.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/ring_buffer.hpp>

#include <benchmark/benchmark.h>

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <numeric>
#include <vector>

namespace {

// --- Short sequences built and dropped in a loop: the inline-storage use case ------------------

template <class Vector>
void BM_BuildShortSequence(benchmark::State& state) {
    const auto count = static_cast<int>(state.range(0));
    for (auto _ : state) {
        Vector v;
        for (int i = 0; i < count; ++i) {
            v.push_back(i);
        }
        benchmark::DoNotOptimize(v.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * count);
}
BENCHMARK(BM_BuildShortSequence<std::vector<int>>)->Arg(4)->Arg(16);
BENCHMARK(BM_BuildShortSequence<degitx::Array<int, 16>>)->Arg(4)->Arg(16);

// Beyond the inline capacity both allocate: the growth path must not be slower.
template <class Vector>
void BM_BuildLongSequence(benchmark::State& state) {
    for (auto _ : state) {
        Vector v;
        for (int i = 0; i < 1000; ++i) {
            v.push_back(i);
        }
        benchmark::DoNotOptimize(v.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * 1000);
}
BENCHMARK(BM_BuildLongSequence<std::vector<int>>);
BENCHMARK(BM_BuildLongSequence<degitx::Array<int, 16>>);

// Heap arrays against std::vector: growth from nothing, then pushes into reserved room.
struct Matrix {
    float values[16];
};

template <class Vector>
void BM_Grow(benchmark::State& state) {
    const auto count = static_cast<std::size_t>(state.range(0));
    for (auto _ : state) {
        Vector v;
        for (std::size_t i = 0; i < count; ++i) {
            v.emplace_back();
        }
        benchmark::DoNotOptimize(v.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(count));
}
BENCHMARK(BM_Grow<std::vector<std::uint64_t>>)->Arg(8)->Arg(1000)->Arg(100000);
BENCHMARK(BM_Grow<degitx::Array<std::uint64_t>>)->Arg(8)->Arg(1000)->Arg(100000);
BENCHMARK(BM_Grow<std::vector<Matrix>>)->Arg(1000);
BENCHMARK(BM_Grow<degitx::Array<Matrix>>)->Arg(1000);
BENCHMARK(BM_Grow<std::vector<std::unique_ptr<int>>>)->Arg(1000);
BENCHMARK(BM_Grow<degitx::Array<std::unique_ptr<int>>>)->Arg(1000);

// The same with an argument, which must not be forced into memory by the growth it may cause.
template <class Vector>
void BM_GrowPush(benchmark::State& state) {
    for (auto _ : state) {
        Vector v;
        for (std::uint64_t i = 0; i < 1000; ++i) {
            v.push_back(i);
        }
        benchmark::DoNotOptimize(v.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * 1000);
}
BENCHMARK(BM_GrowPush<std::vector<std::uint64_t>>);
BENCHMARK(BM_GrowPush<degitx::Array<std::uint64_t>>);

template <class Vector>
void BM_RefillReserved(benchmark::State& state) {
    Vector v;
    v.reserve(1000);
    for (auto _ : state) {
        v.clear();
        for (std::uint64_t i = 0; i < 1000; ++i) {
            v.push_back(i);
        }
        benchmark::DoNotOptimize(v.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * 1000);
}
using ResourceArray = degitx::Array<std::uint64_t, 0, degitx::PmrAllocator<std::uint64_t>>;
BENCHMARK(BM_RefillReserved<std::vector<std::uint64_t>>);
BENCHMARK(BM_RefillReserved<degitx::Array<std::uint64_t>>);
BENCHMARK(BM_RefillReserved<ResourceArray>);

// --- FIFO: RingBuffer vs std::deque -----------------------------------------------------------

template <class Queue>
void BM_Fifo(benchmark::State& state) {
    Queue queue;
    for (int i = 0; i < 64; ++i) {
        queue.push_back(i);
    }
    std::int64_t sum = 0;
    for (auto _ : state) {
        queue.push_back(static_cast<int>(sum & 0xff));
        sum += queue.front();
        queue.pop_front();
    }
    benchmark::DoNotOptimize(sum);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Fifo<std::deque<int>>);
BENCHMARK(BM_Fifo<degitx::RingBuffer<int>>);

template <class Queue>
void BM_FifoCreateAndFill(benchmark::State& state) {
    for (auto _ : state) {
        Queue queue;
        for (int i = 0; i < 8; ++i) {
            queue.push_back(i);
        }
        benchmark::DoNotOptimize(queue.front());
    }
}
BENCHMARK(BM_FifoCreateAndFill<std::deque<int>>);
BENCHMARK(BM_FifoCreateAndFill<degitx::RingBuffer<int>>);

// --- Callables -------------------------------------------------------------------------------

// A capture of 32 bytes: past the small-buffer of std::function in libstdc++ (16 bytes) and
// MSVC STL (up to ~56 bytes, so MSVC may stay inline), within InplaceFunction's 48 (the default
// capacity on 64-bit targets, given explicitly so that 32-bit targets measure the same).
struct Payload {
    std::array<std::uint64_t, 4> words{1, 2, 3, 4};
};

template <class Function>
void BM_CreateAndCallCallable(benchmark::State& state) {
    Payload payload;
    for (auto _ : state) {
        benchmark::DoNotOptimize(payload);
        Function fn = [payload](std::uint64_t x) {
            return x + payload.words[0] + payload.words[3];
        };
        benchmark::DoNotOptimize(fn(1));
    }
}
BENCHMARK(BM_CreateAndCallCallable<std::function<std::uint64_t(std::uint64_t)>>);
BENCHMARK(BM_CreateAndCallCallable<degitx::InplaceFunction<std::uint64_t(std::uint64_t), 48>>);

template <class Function>
void BM_CallStored(benchmark::State& state) {
    std::uint64_t offset = 3;
    benchmark::DoNotOptimize(offset);
    Function fn = [offset](std::uint64_t x) {
        return x + offset;
    };
    std::uint64_t value = 0;
    for (auto _ : state) {
        value = fn(value);
        benchmark::DoNotOptimize(value);
    }
}
BENCHMARK(BM_CallStored<std::function<std::uint64_t(std::uint64_t)>>);
BENCHMARK(BM_CallStored<degitx::InplaceFunction<std::uint64_t(std::uint64_t)>>);

// A callback parameter: the FunctionRef use case.
DEGITX_NOINLINE std::uint64_t sum_with(degitx::FunctionRef<std::uint64_t(std::uint64_t)> fn,
                                       std::uint64_t n) {
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; i < n; ++i) {
        total += fn(i);
    }
    return total;
}

DEGITX_NOINLINE std::uint64_t
sum_with_function(const std::function<std::uint64_t(std::uint64_t)>& fn, std::uint64_t n) {
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; i < n; ++i) {
        total += fn(i);
    }
    return total;
}

void BM_CallbackParameter_FunctionRef(benchmark::State& state) {
    std::uint64_t scale = 3;
    benchmark::DoNotOptimize(scale);
    for (auto _ : state) {
        benchmark::DoNotOptimize(sum_with([scale](std::uint64_t i) { return i * scale; }, 64));
    }
    state.SetItemsProcessed(state.iterations() * 64);
}
BENCHMARK(BM_CallbackParameter_FunctionRef);

void BM_CallbackParameter_StdFunction(benchmark::State& state) {
    std::uint64_t scale = 3;
    benchmark::DoNotOptimize(scale);
    for (auto _ : state) {
        benchmark::DoNotOptimize(
            sum_with_function([scale](std::uint64_t i) { return i * scale; }, 64));
    }
    state.SetItemsProcessed(state.iterations() * 64);
}
BENCHMARK(BM_CallbackParameter_StdFunction);

} // namespace
