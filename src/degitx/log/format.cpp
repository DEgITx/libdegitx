#include <degitx/core/time.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/log/platform/local_time.hpp>
#include <degitx/log/sink.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ratio>
#include <string>
#include <string_view>

namespace degitx::log {
namespace {

constexpr std::string_view kHexDigits = "0123456789abcdef";

// Bytes that are copied as they are: printable ASCII. Everything else takes the slow path.
[[nodiscard]] constexpr bool is_plain(unsigned char byte) noexcept {
    return byte >= 0x20 && byte < 0x7F;
}

// Writes the last `width` decimal digits of `value` at `at`; returns the position after them.
char* put_digits(char* at, unsigned value, std::size_t width) noexcept {
    for (std::size_t i = width; i > 0; --i) {
        at[i - 1] = static_cast<char>('0' + (value % 10));
        value /= 10;
    }
    return at + width;
}

// The offset of local time from UTC, in whole minutes as RFC 3339 has it. The system is asked once
// per minute of log time: clocks change on a whole minute, so the answer holds for all of it. The
// minute and its offset are one atomic word, so sinks on several threads need no lock; at worst
// two of them ask the same question.
[[nodiscard]] std::chrono::minutes utc_offset(UtcTime time) noexcept {
    // The minute since 1970 above, the offset (biased, to be positive) in the low bits.
    constexpr int kOffsetBits = 12;
    constexpr std::int64_t kOffsetBias = std::int64_t{1} << (kOffsetBits - 1);
    constexpr std::int64_t kOffsetMask = (std::int64_t{1} << kOffsetBits) - 1;
    static constinit std::atomic<std::int64_t> cache{INT64_MIN}; // no minute a UtcTime can have

    // Not std::chrono::minutes, which has 32 bits in MSVC's library: enough until the year 6053.
    using Minutes = std::chrono::duration<std::int64_t, std::ratio<60>>;
    const std::int64_t minute = std::chrono::floor<Minutes>(time).time_since_epoch().count();
    const std::int64_t cached = cache.load(std::memory_order_relaxed);
    if (cached >> kOffsetBits == minute) {
        return std::chrono::minutes((cached & kOffsetMask) - kOffsetBias);
    }
    // No sane clock is outside these years, and not every system can convert them.
    constexpr std::int64_t kFirst = degitx::detail::days_from_civil(1601, 1, 1) * 24 * 60;
    constexpr std::int64_t kEnd = degitx::detail::days_from_civil(10000, 1, 1) * 24 * 60;
    if (minute < kFirst || minute >= kEnd) {
        return {};
    }
    const auto offset =
        std::chrono::duration_cast<std::chrono::minutes>(detail::system_utc_offset(time));
    if (offset <= -std::chrono::days(1) || offset >= std::chrono::days(1)) {
        return {}; // no zone is that far away; the cache could not hold it either
    }
    cache.store((minute * (kOffsetMask + 1)) + offset.count() + kOffsetBias,
                std::memory_order_relaxed);
    return offset;
}

[[nodiscard]] std::string_view level_color(Level level) noexcept {
    switch (level) {
    case Level::trace:
        return "\x1b[90m"; // bright black (gray)
    case Level::debug:
        return "\x1b[36m"; // cyan
    case Level::info:
        return "\x1b[32m"; // green
    case Level::warn:
        return "\x1b[33m"; // yellow
    case Level::error:
        return "\x1b[1;31m"; // bold red
    case Level::off:
        break;
    }
    return {};
}

// Colors for categories, from the 256-color palette: legible on black and on white, distinct from
// each other, and none of them the red, yellow, green or cyan of the levels.
constexpr std::array<std::string_view, 14> kCategoryColors = {
    "\x1b[38;5;202m", // orange
    "\x1b[38;5;137m", // tan
    "\x1b[38;5;136m", // ochre
    "\x1b[38;5;36m",  // teal
    "\x1b[38;5;33m",  // blue
    "\x1b[38;5;67m",  // steel blue
    "\x1b[38;5;104m", // slate
    "\x1b[38;5;141m", // lavender
    "\x1b[38;5;171m", // orchid
    "\x1b[38;5;201m", // magenta
    "\x1b[38;5;133m", // plum
    "\x1b[38;5;206m", // pink
    "\x1b[38;5;198m", // rose
    "\x1b[38;5;175m", // dusty pink
};

[[nodiscard]] std::string_view category_color(const Category& category) noexcept {
    return kCategoryColors[category.name_hash() % kCategoryColors.size()];
}

constexpr std::string_view kDim = "\x1b[2m";
constexpr std::string_view kReset = "\x1b[0m";

// The file name without directories (either separator, as __FILE__ may use both on Windows).
[[nodiscard]] std::string_view base_name(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// Every line of the message on a line of its own. Those after the first are indented, so that none
// of them can pass for a record.
void append_lines(std::string& out, std::string_view message) {
    const std::size_t last = message.find_last_not_of("\r\n");
    message = message.substr(0, last == std::string_view::npos ? 0 : last + 1);
    while (true) {
        const std::size_t end = message.find('\n');
        std::string_view line = message.substr(0, end);
        if (end != std::string_view::npos && line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        append_escaped(out, line);
        if (end == std::string_view::npos) {
            return;
        }
        out += "\n    ";
        message.remove_prefix(end + 1);
    }
}

} // namespace

std::string_view level_label(Level level) noexcept {
    switch (level) {
    case Level::trace:
        return "TRACE";
    case Level::debug:
        return "DEBUG";
    case Level::info:
        return "INFO";
    case Level::warn:
        return "WARN";
    case Level::error:
        return "ERROR";
    case Level::off:
        return "OFF";
    }
    return "?";
}

void append_timestamp(std::string& out, UtcTime time, TimeFormat format) {
    if (format == TimeFormat::none) {
        return;
    }
    const bool utc = format == TimeFormat::utc;
    const std::chrono::minutes offset = utc ? std::chrono::minutes(0) : utc_offset(time);
    const UtcDateTime date = to_date_time(time + offset);

    std::array<char, 32> text{};
    char* at = text.data();
    // Years outside 0..9999 cannot appear in log records from a sane clock; print them anyway.
    if (date.year < 0 || date.year > 9999) {
        out += std::to_string(date.year);
    } else {
        at = put_digits(at, static_cast<unsigned>(date.year), 4);
    }
    *at++ = '-';
    at = put_digits(at, date.month, 2);
    *at++ = '-';
    at = put_digits(at, date.day, 2);
    *at++ = utc ? 'T' : ' ';
    at = put_digits(at, date.hour, 2);
    *at++ = ':';
    at = put_digits(at, date.minute, 2);
    *at++ = ':';
    at = put_digits(at, date.second, 2);
    *at++ = '.';
    at = put_digits(at, date.microsecond / 1000, 3);
    if (utc) {
        *at++ = 'Z';
    } else if (format == TimeFormat::local_offset) {
        *at++ = offset.count() < 0 ? '-' : '+';
        const auto minutes = static_cast<unsigned>(std::chrono::abs(offset).count());
        at = put_digits(at, minutes / 60, 2);
        *at++ = ':';
        at = put_digits(at, minutes % 60, 2);
    }
    out.append(text.data(), at);
}

void append_escaped(std::string& out, std::string_view message) {
    std::size_t position = 0;
    while (position < message.size()) {
        // Copy the longest run of printable ASCII at once: the common case.
        std::size_t run = position;
        while (run < message.size() && is_plain(static_cast<unsigned char>(message[run]))) {
            ++run;
        }
        out.append(message, position, run - position);
        position = run;
        if (position == message.size()) {
            break;
        }

        const auto byte = static_cast<unsigned char>(message[position]);
        if (byte < 0x80) { // a C0 control or DEL
            switch (byte) {
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                out += "\\x";
                out += kHexDigits[byte >> 4U];
                out += kHexDigits[byte & 0xFU];
                break;
            }
            ++position;
            continue;
        }

        const Utf8Decoded decoded = utf8_decode(message.substr(position));
        if (!decoded.valid) {
            utf8_append(out, kReplacementCharacter);
        } else if (decoded.code_point <= 0x9F) {
            // C1 controls (U+0080..U+009F): some terminals act on them like ESC sequences.
            out += "\\u{";
            out += kHexDigits[(decoded.code_point >> 4U) & 0xFU];
            out += kHexDigits[decoded.code_point & 0xFU];
            out += '}';
        } else {
            out.append(message, position, decoded.size);
        }
        position += decoded.size;
    }
}

void append_line(std::string& out, const Record& record, const LineFormat& format) {
    if (format.time != TimeFormat::none) {
        if (format.color) {
            out += kDim;
        }
        append_timestamp(out, record.time, format.time);
        if (format.color) {
            out += kReset;
        }
        out += ' ';
    }
    if (format.level) {
        const std::string_view label = level_label(record.level);
        if (format.color) {
            out += level_color(record.level);
        }
        out += label;
        if (format.color) {
            out += kReset;
        }
        out.append(label.size() < 5 ? 5 - label.size() + 1 : 1, ' ');
    }
    if (format.thread) {
        out += '[';
        out += std::to_string(record.thread_id);
        out += "] ";
    }
    if (record.category != nullptr) {
        const bool colored = format.color && format.category_color;
        if (colored) {
            out += category_color(*record.category);
        }
        out += record.category->name();
        if (colored) {
            out += kReset;
        }
        out += ": ";
    }
    if (format.multiline) {
        append_lines(out, record.message);
    } else {
        append_escaped(out, record.message);
    }
    if (format.source && !record.file.empty()) {
        out += " (";
        append_escaped(out, base_name(record.file));
        out += ':';
        out += std::to_string(record.line);
        out += ')';
    }
    out += '\n';
}

} // namespace degitx::log
