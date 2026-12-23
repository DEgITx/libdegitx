// String vs std::string: names (within 23 characters, beyond the 15 of std::string with MSVC and
// GCC), paths (on the heap in both), a caption rewritten every frame, building text.

#include <degitx/core/fixed_string.hpp>
#include <degitx/core/string.hpp>

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

// Lengths vary around the nominal one, so that the branches on the length are not free.
std::vector<std::string> texts(std::size_t length) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < 1024; ++i) {
        out.emplace_back(length - (i * 2654435761U >> 7U) % 4, static_cast<char>('a' + i % 26));
    }
    return out;
}

template <class S>
void BM_StringConstruct(benchmark::State& state) {
    const auto source = texts(static_cast<std::size_t>(state.range(0)));
    std::size_t i = 0;
    for (auto _ : state) {
        const S text{std::string_view(source[i++ % 1024])};
        benchmark::DoNotOptimize(text.data());
    }
}

template <class S>
void BM_StringCopy(benchmark::State& state) {
    std::vector<S> source;
    for (const std::string& text : texts(static_cast<std::size_t>(state.range(0)))) {
        source.emplace_back(std::string_view(text));
    }
    std::size_t i = 0;
    for (auto _ : state) {
        const S text(source[i++ % 1024]);
        benchmark::DoNotOptimize(text.data());
    }
}

template <class S>
void BM_StringMove(benchmark::State& state) {
    std::vector<S> a;
    for (const std::string& text : texts(static_cast<std::size_t>(state.range(0)))) {
        a.emplace_back(std::string_view(text));
    }
    std::vector<S> b(a.size());
    std::size_t i = 0;
    for (auto _ : state) {
        b[i % 1024] = std::move(a[i % 1024]);
        benchmark::DoNotOptimize(b[i % 1024].data());
        if (++i % 1024 == 0) {
            std::swap(a, b);
        }
    }
}

template <class S>
void BM_StringAssign(benchmark::State& state) {
    const auto source = texts(static_cast<std::size_t>(state.range(0)));
    S text;
    text.reserve(100);
    std::size_t i = 0;
    for (auto _ : state) {
        text = std::string_view(source[i++ % 1024]);
        benchmark::DoNotOptimize(text.data());
    }
}

template <class S>
void BM_StringPushBack(benchmark::State& state) {
    const auto length = static_cast<std::size_t>(state.range(0));
    for (auto _ : state) {
        S text;
        for (std::size_t i = 0; i < length; ++i) {
            text.push_back(static_cast<char>('a' + i % 16));
        }
        benchmark::DoNotOptimize(text.data());
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}

template <class S>
void BM_StringAppendWords(benchmark::State& state) {
    S text;
    for (auto _ : state) {
        text.clear();
        for (int i = 0; i < 100; ++i) {
            text.append(std::string_view("resource"));
            text.append(std::string_view(", "));
        }
        benchmark::DoNotOptimize(text.data());
    }
    state.SetItemsProcessed(state.iterations() * 200);
}

// The same with words whose length the compiler does not know. Above it turns a copy into one or
// two stores, which it does better for std::string (ADR 0028).
template <class S>
void BM_StringAppendViews(benchmark::State& state) {
    std::vector<std::string> words;
    for (std::size_t i = 0; i < 100; ++i) {
        words.emplace_back(6 + ((i * 7) % 9), static_cast<char>('a' + (i % 26)));
    }
    S text;
    for (auto _ : state) {
        text.clear();
        for (const std::string& word : words) {
            text.append(std::string_view(word));
        }
        benchmark::DoNotOptimize(text.data());
    }
    state.SetItemsProcessed(state.iterations() * 100);
}

// A name put together from short pieces and characters: stays inside a String.
template <class S>
void BM_StringParts(benchmark::State& state) {
    constexpr std::string_view kPieces[] = {"res", "albedo", "x", "mip7"};
    std::size_t i = 0;
    for (auto _ : state) {
        S text;
        text.append(kPieces[i % 4]);
        text.push_back('.');
        text.append(kPieces[(i + 1) % 4]);
        text.push_back('_');
        text.append(kPieces[(i + 2) % 4]);
        ++i;
        benchmark::DoNotOptimize(text.data());
    }
    state.SetItemsProcessed(state.iterations() * 5);
}

template <class S>
void BM_StringCompare(benchmark::State& state) {
    std::vector<S> source;
    for (const std::string& text : texts(static_cast<std::size_t>(state.range(0)))) {
        source.emplace_back(std::string_view(text));
    }
    std::size_t i = 0;
    std::size_t equal = 0;
    for (auto _ : state) {
        equal += source[i % 1024] == source[(i * 7) % 1024] ? 1U : 0U;
        ++i;
    }
    benchmark::DoNotOptimize(equal);
}

void append_format(degitx::String& text, int frame, double ms) {
    text.append_format("frame {:>6} {:8.3f} ms", frame, ms);
}
template <std::size_t N>
void append_format(degitx::FixedString<N>& text, int frame, double ms) {
    text.append_format("frame {:>6} {:8.3f} ms", frame, ms);
}
void append_format(std::string& text, int frame, double ms) {
    std::format_to(std::back_inserter(text), "frame {:>6} {:8.3f} ms", frame, ms);
}

// A new caption each time, as with a local buffer; std::string of its own goes to the heap.
template <class S>
void BM_StringLocalCaption(benchmark::State& state) {
    int frame = 0;
    for (auto _ : state) {
        S text;
        append_format(text, ++frame, 1.89);
        benchmark::DoNotOptimize(text.data());
    }
}

template <class S>
void BM_StringCaption(benchmark::State& state) {
    S text;
    text.reserve(100);
    int frame = 0;
    for (auto _ : state) {
        text.clear();
        append_format(text, ++frame, 1.89);
        benchmark::DoNotOptimize(text.data());
    }
}

// NOLINTBEGIN(cppcoreguidelines-macro-usage)
#define DEGITX_STRING_BENCH(name)                                                                  \
    BENCHMARK(name<degitx::String>)->Arg(12)->Arg(22)->Arg(60);                                    \
    BENCHMARK(name<std::string>)->Arg(12)->Arg(22)->Arg(60)
// NOLINTEND(cppcoreguidelines-macro-usage)
DEGITX_STRING_BENCH(BM_StringConstruct);
DEGITX_STRING_BENCH(BM_StringCopy);
DEGITX_STRING_BENCH(BM_StringMove);
DEGITX_STRING_BENCH(BM_StringAssign);
DEGITX_STRING_BENCH(BM_StringPushBack);
DEGITX_STRING_BENCH(BM_StringCompare);
BENCHMARK(BM_StringAppendWords<degitx::String>);
BENCHMARK(BM_StringAppendWords<std::string>);
BENCHMARK(BM_StringAppendViews<degitx::String>);
BENCHMARK(BM_StringAppendViews<std::string>);
BENCHMARK(BM_StringParts<degitx::String>);
BENCHMARK(BM_StringParts<std::string>);
BENCHMARK(BM_StringCaption<degitx::String>);
BENCHMARK(BM_StringCaption<std::string>);
BENCHMARK(BM_StringLocalCaption<degitx::FixedString<63>>);
BENCHMARK(BM_StringLocalCaption<degitx::FixedString<511>>);
BENCHMARK(BM_StringLocalCaption<degitx::String>);
BENCHMARK(BM_StringLocalCaption<std::string>);
BENCHMARK(BM_StringConstruct<degitx::FixedString<63>>)->Arg(12)->Arg(22)->Arg(60);
BENCHMARK(BM_StringCopy<degitx::FixedString<63>>)->Arg(12)->Arg(22)->Arg(60);
BENCHMARK(BM_StringAppendWords<degitx::FixedString<1023>>);
BENCHMARK(BM_StringAppendViews<degitx::FixedString<1023>>);

} // namespace
