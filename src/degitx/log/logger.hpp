#pragma once

// The process-wide logger: log statements, sinks, synchronous and asynchronous delivery.
//
//   DEGITX_LOG_CATEGORY(kLogApp, "app");
//
//   int main() {
//       log::add_sink(log::console_sink());
//       DEGITX_TRY_ASSIGN(auto file, log::file_sink("/var/log/app/app.log"));
//       log::add_sink(file);
//       DEGITX_TRY_ASSIGN(log::AsyncLogging async, log::AsyncLogging::start());
//       DEGITX_LOG_INFO(kLogApp, "started, pid {}", sys::process_id());
//       ...
//   }   // ~AsyncLogging delivers what is queued and stops the worker
//
// A statement checks its category's level (one atomic load); only when enabled are its
// arguments evaluated and the message formatted with std::format, into a 1 KiB stack buffer: no
// allocation unless the message is longer. The record then goes to the sinks:
//  - synchronously by default: the logging thread calls the sinks before the statement returns;
//  - asynchronously while an AsyncLogging object lives: the record is copied into a bounded
//    lock-free queue and a worker thread delivers it, in batches. A full queue drops the record
//    (counted, and reported by a warning in category "degitx.log" once the queue drains):
//    a slow disk must not stall the program.
// Records from one thread reach the sinks in the order they were logged, in either mode and
// across mode changes. With no sinks, enabled statements skip formatting too.
//
// Logs are the inherently process-wide facility the library allows itself: they must work before
// and after everything else, so the logger's state is never destroyed. Records still queued
// when the process exits without destroying its AsyncLogging object are lost.
//
// Thread-safety: everything here is thread-safe, except that sinks must not call add_sink,
// remove_sink, clear_sinks or AsyncLogging (a checked failure: it would deadlock).

#include <degitx/core/assert.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>
#include <degitx/log/category.hpp>
#include <degitx/log/sink.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <memory_resource>
#include <string_view>

namespace degitx::log {

// Adds a sink; adding one that is already present does nothing. Takes effect for the next
// record.
DEGITX_API void add_sink(std::shared_ptr<Sink> sink);

// Removes a sink; false if it was not present. When this returns, the logger no longer calls the
// sink (a delivery in progress on another thread is waited for).
DEGITX_API bool remove_sink(const Sink& sink);

// Removes all sinks, as above.
DEGITX_API void clear_sinks();

// Delivers everything logged before the call and flushes every sink. In asynchronous mode
// it waits for the worker (without polling).
DEGITX_API void flush();

// As flush(), but gives up at the deadline: for crash and assertion handlers, where a stuck sink
// or a dead worker must not hang the process. Returns true if everything was delivered and
// flushed. Never waits for itself: called from a sink (or the worker), it skips the sinks.
DEGITX_API bool flush(std::chrono::milliseconds timeout);

// Records dropped since the process started: queue full in asynchronous mode, or logged from
// inside a sink. A growing number means logging is too heavy for its sinks.
[[nodiscard]] DEGITX_API std::uint64_t dropped_records() noexcept;

struct AsyncOptions {
    // Queue slots, rounded up to a power of two. A slot takes 264 bytes and holds a message of up
    // to 192, so the default is 2 MiB while logging runs asynchronously.
    std::size_t queue_capacity = 8192;
    // Blocks of 1 KiB for the longer messages that are queued at one time. A message that finds
    // none free, or is longer than a block, is allocated: with enough blocks, statements of up to
    // 1 KiB never allocate. 0 allocates every message over 192 bytes.
    std::size_t long_messages = 256;
    // Where the slots and the blocks come from; null is new and delete. Must outlive the delivery.
    std::pmr::memory_resource* memory = nullptr;
};

// Asynchronous delivery for its lifetime: starting creates the queue and the worker thread
// ("degitx-log"); destroying the object delivers everything queued, stops the worker and goes
// back to synchronous delivery. At most one exists at a time. Records logged concurrently with
// the start or the stop are neither lost nor reordered per thread.
class AsyncLogging {
public:
    // Errc::invalid_state if asynchronous delivery is already running; Errc::invalid_argument for
    // sizes out of range; Errc::resource_exhausted if the thread cannot be started.
    [[nodiscard]] DEGITX_API static Result<AsyncLogging> start(const AsyncOptions& options = {});

    AsyncLogging() noexcept = default; // not running; for later assignment
    DEGITX_API AsyncLogging(AsyncLogging&& other) noexcept;
    DEGITX_API AsyncLogging& operator=(AsyncLogging&& other) noexcept;
    AsyncLogging(const AsyncLogging&) = delete;
    AsyncLogging& operator=(const AsyncLogging&) = delete;
    DEGITX_API ~AsyncLogging();

    [[nodiscard]] bool running() const noexcept { return running_; }

    // Delivers what is queued and stops, as the destructor does. Idempotent.
    DEGITX_API void stop() noexcept;

private:
    explicit AsyncLogging(bool running) noexcept : running_(running) {}

    bool running_ = false;
};

// An assertion handler for set_assert_handler(): logs the failure as an error in category
// "degitx.assert" and flushes (one second at most) before the process aborts. Without sinks, or
// if the flush does not complete, it also writes the standard report to stderr.
DEGITX_API void assert_handler(const AssertFailure& failure) noexcept;

namespace detail {

// Test seam: how long the asynchronous worker spins for more records before it sleeps
// (cpu_relax rounds; the default is 256). Tests set 0 to make it sleep after every batch.
DEGITX_API void set_worker_spin_rounds(int rounds) noexcept;

// Formats and delivers one enabled statement.
DEGITX_API void vwrite(const Category& category, Level level, const char* file, std::uint32_t line,
                       std::string_view format, std::format_args args) noexcept;

template <class... Args>
void write(const Category& category, Level level, const char* file, std::uint32_t line,
           std::format_string<Args...> format, const Args&... args) noexcept {
    // One non-template function does the formatting: the per-call-site code stays small.
    vwrite(category, level, file, line, format.get(), std::make_format_args(args...));
}

// The limit is an argument, read where the macro expands: it may differ between translation
// units without making this function's definitions differ.
[[nodiscard]] constexpr bool compiled_in(Level level, int min_level) noexcept {
    return static_cast<int>(level) >= min_level;
}

} // namespace detail
} // namespace degitx::log

// DEGITX_LOG(category, level, format, args...): logs if `level` (a constant log::Level) is
// compiled in and enabled for `category`. Arguments are evaluated only then. The format string
// is checked at compile time.
#define DEGITX_LOG(category, level, ...)                                                           \
    do {                                                                                           \
        if constexpr (::degitx::log::detail::compiled_in((level), DEGITX_LOG_MIN_LEVEL)) {         \
            if ((category).enabled(level)) {                                                       \
                ::degitx::log::detail::write((category), (level), __FILE__,                        \
                                             static_cast<::std::uint32_t>(__LINE__), __VA_ARGS__); \
            }                                                                                      \
        }                                                                                          \
    } while (false)

#define DEGITX_LOG_TRACE(category, ...)                                                            \
    DEGITX_LOG(category, ::degitx::log::Level::trace, __VA_ARGS__)
#define DEGITX_LOG_DEBUG(category, ...)                                                            \
    DEGITX_LOG(category, ::degitx::log::Level::debug, __VA_ARGS__)
#define DEGITX_LOG_INFO(category, ...) DEGITX_LOG(category, ::degitx::log::Level::info, __VA_ARGS__)
#define DEGITX_LOG_WARN(category, ...) DEGITX_LOG(category, ::degitx::log::Level::warn, __VA_ARGS__)
#define DEGITX_LOG_ERROR(category, ...)                                                            \
    DEGITX_LOG(category, ::degitx::log::Level::error, __VA_ARGS__)
