// Logging costs on the calling thread:
//  - a statement below its category's level (target: about a nanosecond);
//  - an enabled statement delivered synchronously to a null sink (formatting + delivery), and to
//    a sink that lays out the line as the console and file sinks do (without the I/O);
//  - an enabled statement in asynchronous mode (formatting + enqueue) with N producer threads;
//  - append_line for one record (the sink-side layout and escaping).

#include <degitx/log/log.hpp>

#include <benchmark/benchmark.h>

#include <cstdint>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace degitx::log {
namespace {

DEGITX_LOG_CATEGORY(kBench, "bench");

class NullSink final : public Sink {
public:
    void write(const Record& record) noexcept override {
        benchmark::DoNotOptimize(record.message.data());
    }
};

class LineSink final : public Sink {
public:
    void write(const Record& record) noexcept override {
        line_.clear();
        append_line(line_, record);
        benchmark::DoNotOptimize(line_.data());
    }

private:
    std::string line_;
};

void use_sink(std::shared_ptr<Sink> sink) {
    clear_sinks();
    add_sink(std::move(sink));
    static_cast<void>(set_levels("info"));
}

void BM_log_disabled(benchmark::State& state) {
    use_sink(std::make_shared<NullSink>());
    std::uint64_t i = 0;
    for (auto _ : state) {
        DEGITX_LOG_DEBUG(kBench, "request {} took {} us from {}", ++i, 125, "192.0.2.1");
    }
    clear_sinks();
}
BENCHMARK(BM_log_disabled);

void BM_log_sync_null_sink(benchmark::State& state) {
    use_sink(std::make_shared<NullSink>());
    std::uint64_t i = 0;
    for (auto _ : state) {
        DEGITX_LOG_INFO(kBench, "request {} took {} us from {}", ++i, 125, "192.0.2.1");
    }
    clear_sinks();
}
BENCHMARK(BM_log_sync_null_sink);

void BM_log_sync_line_sink(benchmark::State& state) {
    use_sink(std::make_shared<LineSink>());
    std::uint64_t i = 0;
    for (auto _ : state) {
        DEGITX_LOG_INFO(kBench, "request {} took {} us from {}", ++i, 125, "192.0.2.1");
    }
    clear_sinks();
}
BENCHMARK(BM_log_sync_line_sink);

// A message of `size` characters, longer than a slot of the asynchronous queue holds.
void BM_log_sync_long(benchmark::State& state) {
    use_sink(std::make_shared<NullSink>());
    const std::string text(static_cast<std::size_t>(state.range(0)), 'x');
    for (auto _ : state) {
        DEGITX_LOG_INFO(kBench, "{}", text);
    }
    clear_sinks();
}
BENCHMARK(BM_log_sync_long)->Arg(300)->Arg(900)->Arg(5000);

// Asynchronous delivery around the multi-threaded run (Setup/Teardown run once, outside it).
std::optional<AsyncLogging> g_async;
std::uint64_t g_dropped_at_start = 0;

void start_async(const benchmark::State& /*state*/) {
    use_sink(std::make_shared<NullSink>());
    g_dropped_at_start = dropped_records();
    g_async.emplace(AsyncLogging::start({.queue_capacity = 65536}).value());
}

void stop_async(const benchmark::State& /*state*/) {
    g_async.reset();
    clear_sinks();
}

void BM_log_async(benchmark::State& state) {
    std::uint64_t i = 0;
    for (auto _ : state) {
        DEGITX_LOG_INFO(kBench, "request {} took {} us from {}", ++i, 125, "192.0.2.1");
    }
    // Records the worker could not keep up with (it delivers to a null sink).
    if (state.thread_index() == 0) {
        // The share of records the worker could not keep up with (all threads together).
        state.counters["dropped"] =
            benchmark::Counter(static_cast<double>(dropped_records() - g_dropped_at_start) /
                               (static_cast<double>(state.iterations()) * state.threads()));
    }
}
BENCHMARK(BM_log_async)->Setup(start_async)->Teardown(stop_async)->ThreadRange(1, 8)->UseRealTime();

// Long messages take a block of the queue's, or the heap when the worker holds all of them.
void BM_log_async_long(benchmark::State& state) {
    const std::string text(static_cast<std::size_t>(state.range(0)), 'x');
    for (auto _ : state) {
        DEGITX_LOG_INFO(kBench, "{}", text);
    }
}
BENCHMARK(BM_log_async_long)
    ->Setup(start_async)
    ->Teardown(stop_async)
    ->Arg(300)
    ->Arg(900)
    ->UseRealTime();

// The std::format part of an enabled statement, for comparison.
void BM_std_format_baseline(benchmark::State& state) {
    std::string out;
    std::uint64_t i = 0;
    for (auto _ : state) {
        out.clear();
        std::format_to(std::back_inserter(out), "request {} took {} us from {}", ++i, 125,
                       "192.0.2.1");
        benchmark::DoNotOptimize(out.data());
    }
}
BENCHMARK(BM_std_format_baseline);

void BM_append_line(benchmark::State& state, const LineFormat& format) {
    const std::string_view message = "request 12345 took 125 us from 192.0.2.1 (cache: hit)";
    const Record record{
        .level = Level::info,
        .category = &kBench,
        .time = utc_now(),
        .thread_id = 18244,
        .message = message,
        .file = __FILE__,
        .line = 1,
    };
    std::string line;
    for (auto _ : state) {
        line.clear();
        append_line(line, record, format);
        benchmark::DoNotOptimize(line.data());
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(message.size()));
}
BENCHMARK_CAPTURE(BM_append_line, utc, LineFormat{.time = TimeFormat::utc});
BENCHMARK_CAPTURE(BM_append_line, local, LineFormat{});
BENCHMARK_CAPTURE(BM_append_line, local_color, LineFormat{.color = true});

} // namespace
} // namespace degitx::log
