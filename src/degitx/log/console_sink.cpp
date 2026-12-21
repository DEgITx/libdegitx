#include <degitx/log/platform/console_platform.hpp>
#include <degitx/log/sinks.hpp>
#include <degitx/sys/environment.hpp>

#include <memory>
#include <optional>
#include <string>

namespace degitx::log {
namespace {

// Output is written when a batch ends, or earlier once this much is buffered.
constexpr std::size_t kWriteThreshold = std::size_t{64} * 1024;

// The journal's syslog priority prefix (sd-daemon.h: SD_ERR "<3>" ... SD_DEBUG "<7>").
[[nodiscard]] char journal_priority(Level level) noexcept {
    switch (level) {
    case Level::error:
        return '3';
    case Level::warn:
        return '4';
    case Level::info:
        return '6';
    case Level::trace:
    case Level::debug:
    case Level::off:
        break;
    }
    return '7';
}

class ConsoleSink final : public Sink {
public:
    ConsoleSink(detail::ConsoleTarget target, LineFormat format)
        : target_(target), format_(format) {}

    // Allocation failure terminates (ARCHITECTURE §6.3); nothing else here throws.
    // NOLINTNEXTLINE(bugprone-exception-escape)
    void write(const Record& record) noexcept override {
        if (target_.journal) {
            buffer_ += '<';
            buffer_ += journal_priority(record.level);
            buffer_ += '>';
            append_line(buffer_, record, kJournalFormat);
        } else {
            append_line(buffer_, record, format_);
        }
        if (buffer_.size() >= kWriteThreshold) {
            flush();
        }
    }

    void flush() noexcept override { // NOLINT(bugprone-exception-escape): as write()
        detail::write_console(target_, buffer_);
        buffer_.clear();
        if (buffer_.capacity() > 4 * kWriteThreshold) {
            buffer_.shrink_to_fit(); // after a burst of huge messages
        }
    }

private:
    // The journal records time, process and thread itself, and shows levels in color.
    static constexpr LineFormat kJournalFormat{
        .time = TimeFormat::none, .level = false, .thread = false};

    detail::ConsoleTarget target_;
    LineFormat format_;
    std::string buffer_;
};

[[nodiscard]] bool use_color(ColorMode mode, const detail::ConsoleTarget& target) {
    switch (mode) {
    case ColorMode::always:
        return true;
    case ColorMode::never:
        return false;
    case ColorMode::automatic:
        break;
    }
    if (!target.terminal) {
        return false;
    }
    // https://no-color.org: any non-empty value disables colors.
    const std::optional<std::string> no_color = sys::get_env("NO_COLOR");
    return !no_color || no_color->empty();
}

} // namespace

std::shared_ptr<Sink> console_sink(const ConsoleOptions& options) {
    const detail::ConsoleTarget target = detail::open_console(options.stream);
    LineFormat format = options.format;
    format.color = use_color(options.color, target);
    return std::make_shared<ConsoleSink>(target, format);
}

} // namespace degitx::log
