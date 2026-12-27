#include <degitx/core/result.hpp>

#include <benchmark/benchmark.h>

#include <cstdint>
#include <string_view>

namespace {

using degitx::Errc;
using degitx::Error;
using degitx::Result;

// Opaque inputs keep the optimizer from folding whole call chains.
DEGITX_NOINLINE Result<int> leaf(int v) {
    if (v < 0) [[unlikely]] {
        return Errc::out_of_range;
    }
    return v + 1;
}

DEGITX_NOINLINE Result<int> middle(int v) {
    DEGITX_TRY_ASSIGN(const int x, leaf(v));
    return x * 2;
}

DEGITX_NOINLINE Result<int> top(int v) {
    DEGITX_TRY_ASSIGN(const int x, middle(v));
    return x - 3;
}

// Two fields written apart and copied together, tested and read by hand.
struct Handle {
    std::uint32_t index;
    std::uint32_t generation;
};

DEGITX_NOINLINE Result<Handle> handle_leaf(int v) {
    if (v < 0) [[unlikely]] {
        return Errc::out_of_range;
    }
    return Handle{.index = static_cast<std::uint32_t>(v), .generation = 1};
}

DEGITX_NOINLINE Result<Handle> handle_middle(int v) {
    const Result<Handle> handle = handle_leaf(v);
    if (!handle) {
        return handle.error();
    }
    return handle.value();
}

DEGITX_NOINLINE int plain_leaf(int v) {
    return v < 0 ? -1 : v + 1;
}

DEGITX_NOINLINE int plain_middle(int v) {
    const int x = plain_leaf(v);
    return x < 0 ? x : x * 2;
}

DEGITX_NOINLINE int plain_top(int v) {
    const int x = plain_middle(v);
    return x < 0 ? x : x - 3;
}

// Baseline: the same three-level chain with an in-band error value.
void bm_plain_int_chain(benchmark::State& state) {
    int v = 1;
    for (auto _ : state) {
        benchmark::DoNotOptimize(v);
        benchmark::DoNotOptimize(plain_top(v));
    }
}
BENCHMARK(bm_plain_int_chain);

void bm_result_chain_success(benchmark::State& state) {
    int v = 1;
    for (auto _ : state) {
        benchmark::DoNotOptimize(v);
        benchmark::DoNotOptimize(top(v));
    }
}
BENCHMARK(bm_result_chain_success);

void bm_result_chain_error(benchmark::State& state) {
    int v = -1;
    for (auto _ : state) {
        benchmark::DoNotOptimize(v);
        benchmark::DoNotOptimize(top(v));
    }
}
BENCHMARK(bm_result_chain_error);

void bm_result_handle(benchmark::State& state) {
    int v = 1;
    for (auto _ : state) {
        benchmark::DoNotOptimize(v);
        benchmark::DoNotOptimize(handle_middle(v).value().index);
    }
}
BENCHMARK(bm_result_handle);

void bm_error_from_literal(benchmark::State& state) {
    for (auto _ : state) {
        Error error{Errc::parse_error, "the header is cut off"};
        benchmark::DoNotOptimize(error);
    }
}
BENCHMARK(bm_error_from_literal);

// The same text from a string that is not a literal: copied into a node.
void bm_error_from_string(benchmark::State& state) {
    std::string_view text = "the header is cut off";
    for (auto _ : state) {
        benchmark::DoNotOptimize(text);
        Error error{Errc::parse_error, text};
        benchmark::DoNotOptimize(error);
    }
}
BENCHMARK(bm_error_from_string);

void bm_error_with_context(benchmark::State& state) {
    for (auto _ : state) {
        Error error = Error{Errc::not_found}.with_context("opening file");
        benchmark::DoNotOptimize(error);
    }
}
BENCHMARK(bm_error_with_context);

void bm_error_copy_with_chain(benchmark::State& state) {
    const Error source = Error{Errc::io_error, "disk"}.with_context("saving");
    for (auto _ : state) {
        Error copy = source;
        benchmark::DoNotOptimize(copy);
    }
}
BENCHMARK(bm_error_copy_with_chain);

void bm_error_message(benchmark::State& state) {
    const Error source = Error{Errc::io_error, "disk"}.with_context("saving");
    for (auto _ : state) {
        benchmark::DoNotOptimize(source.message());
    }
}
BENCHMARK(bm_error_message);

} // namespace
