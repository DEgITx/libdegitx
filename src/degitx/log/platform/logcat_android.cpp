#include <degitx/log/sinks.hpp>

#include <android/log.h>

#include <memory>
#include <string>

namespace degitx::log {
namespace {

[[nodiscard]] int logcat_priority(Level level) noexcept {
    switch (level) {
    case Level::trace:
        return ANDROID_LOG_VERBOSE;
    case Level::debug:
        return ANDROID_LOG_DEBUG;
    case Level::info:
        return ANDROID_LOG_INFO;
    case Level::warn:
        return ANDROID_LOG_WARN;
    case Level::error:
    case Level::off:
        break;
    }
    return ANDROID_LOG_ERROR;
}

class LogcatSink final : public Sink {
public:
    explicit LogcatSink(std::string tag) : tag_(std::move(tag)) {}

    void write(const Record& record) noexcept override {
        // logcat records time, process, thread and level itself.
        text_.clear();
        append_line(text_, record,
                    LineFormat{.time = TimeFormat::none, .level = false, .thread = false});
        if (!text_.empty() && text_.back() == '\n') {
            text_.pop_back();
        }
        __android_log_write(logcat_priority(record.level), tag_.c_str(), text_.c_str());
    }

private:
    std::string tag_;
    std::string text_;
};

} // namespace

Result<std::shared_ptr<Sink>> logcat_sink(std::string_view tag) {
    if (tag.empty() || tag.find('\0') != std::string_view::npos) {
        return Error{Errc::invalid_argument, "logcat tag must be non-empty without NUL bytes"};
    }
    return std::shared_ptr<Sink>(std::make_shared<LogcatSink>(std::string(tag)));
}

} // namespace degitx::log
