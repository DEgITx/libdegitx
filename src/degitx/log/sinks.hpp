#pragma once

// The standard sinks.
//
//   log::add_sink(log::console_sink());                          // stderr, colors on terminals
//   DEGITX_TRY_ASSIGN(auto file, log::file_sink(path, {.max_size = 10 << 20, .max_files = 5}));
//   log::add_sink(std::move(file));
//
// Platform sinks exist on every platform and report Errc::unsupported where the facility does
// not: logcat_sink (Android), os_log_sink (Apple), debug_output_sink (Windows).
//
// Thread-safety: the factories are thread-safe. The sinks follow the Sink contract (the logger
// serializes calls).

#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>
#include <degitx/log/sink.hpp>

#include <cstdint>
#include <memory>
#include <string_view>

namespace degitx::log {

enum class ConsoleStream : std::uint8_t {
    standard_error,
    standard_output
};

enum class ColorMode : std::uint8_t {
    automatic, // on terminals, unless the NO_COLOR environment variable is set and not empty
    always,
    never,
};

struct ConsoleOptions {
    ConsoleStream stream = ConsoleStream::standard_error;
    ColorMode color = ColorMode::automatic;
    LineFormat format = {}; // its `color` is ignored: `color` above decides
};

// Writes lines to stderr (or stdout). On a Windows console it writes UTF-16 (WriteConsoleW), so
// any text shows regardless of the console code page, and enables ANSI colors there. When the
// stream is connected to the systemd journal (JOURNAL_STREAM names it), it writes lines with a
// "<N>" priority prefix and without the time, thread and colors, which the journal records itself.
// Write errors are ignored (a closed stderr must not stop the program).
[[nodiscard]] DEGITX_API std::shared_ptr<Sink> console_sink(const ConsoleOptions& options = {});

struct FileOptions {
    // Rotation threshold in bytes: a record that would grow the file beyond it goes to a fresh
    // file (a single longer record is written whole). 0 disables rotation.
    std::uint64_t max_size = std::uint64_t{10} << 20;
    // Rotated files kept: path.1 (newest) .. path.N; the oldest is removed. 0 keeps none (the
    // file is truncated when it reaches max_size).
    std::uint32_t max_files = 5;
    // Rotate a non-empty existing file when the sink opens, so every run starts a new file.
    bool rotate_on_open = false;
    // `color` is ignored. For files that are read in other time zones, consider
    // {.time = TimeFormat::local_offset}.
    LineFormat format = {};
};

// Appends lines to the file at `path` (UTF-8), creating it; the directory must exist. Output is
// buffered per delivery batch and written with one system call per batch. Errors opening the
// file are returned; later write or rotation errors are ignored (logging continues into the
// current file, and rotation is retried at the next record).
[[nodiscard]] DEGITX_API Result<std::shared_ptr<Sink>> file_sink(std::string_view path,
                                                                 const FileOptions& options = {});

// Android: __android_log_write with `tag` and "category: message"; level maps to the logcat
// priority (trace is VERBOSE). The tag is at most 23 bytes on old releases; longer is allowed.
[[nodiscard]] DEGITX_API Result<std::shared_ptr<Sink>> logcat_sink(std::string_view tag);

// Apple: unified logging (os_log) with `subsystem` (reverse DNS, "com.example.app") and the
// record's category as the os_log category; trace and debug map to OS_LOG_TYPE_DEBUG, info to
// INFO, warn to DEFAULT, error to ERROR. Messages are public (not redacted).
[[nodiscard]] DEGITX_API Result<std::shared_ptr<Sink>> os_log_sink(std::string_view subsystem);

// Windows: OutputDebugStringW, for the debugger's output window and DebugView.
[[nodiscard]] DEGITX_API Result<std::shared_ptr<Sink>> debug_output_sink();

} // namespace degitx::log
