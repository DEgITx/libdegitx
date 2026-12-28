#include <degitx/core/platform.hpp>
#include <degitx/core/time.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/log/sink.hpp>
#include <degitx/sys/environment.hpp>

#include <gtest/gtest.h>
#include <support/joining_thread.hpp>

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace degitx::log {
namespace {

DEGITX_LOG_CATEGORY(kFormatNet, "net");

std::string escaped(std::string_view message) {
    std::string out;
    append_escaped(out, message);
    return out;
}

Record sample(Level level, std::string_view message) {
    return Record{
        .level = level,
        .category = &kFormatNet,
        .time = make_utc_time(2026, 12, 13, 10, 15, 30, 123'456).value(),
        .thread_id = 18244,
        .message = message,
        .file = "src/net\\socket.cpp",
        .line = 42,
    };
}

std::string line(const Record& record, const LineFormat& format = {}) {
    std::string out;
    append_line(out, record, format);
    return out;
}

std::string timestamp(UtcTime time, TimeFormat format) {
    std::string out;
    append_timestamp(out, time, format);
    return out;
}

#if !DEGITX_OS_WINDOWS
// Sets the time zone of the process (POSIX notation, which needs no zone database). A minute
// already formatted keeps its offset, so every zone below is tested with minutes of its own.
class TimeZone {
public:
    explicit TimeZone(const char* zone) : previous_(sys::get_env("TZ")) { set(zone); }
    TimeZone(const TimeZone&) = delete;
    TimeZone& operator=(const TimeZone&) = delete;
    TimeZone(TimeZone&&) = delete;
    TimeZone& operator=(TimeZone&&) = delete;
    ~TimeZone() { set(previous_ ? previous_->c_str() : nullptr); }

private:
    static void set(const char* zone) {
        // NOLINTBEGIN(concurrency-mt-unsafe): no other thread runs during these tests
        if (zone != nullptr) {
            ::setenv("TZ", zone, 1);
        } else {
            ::unsetenv("TZ");
        }
        // NOLINTEND(concurrency-mt-unsafe)
    }

    std::optional<std::string> previous_;
};

TEST(LogFormatTest, LocalTimeFollowsDaylightSaving) {
    const TimeZone berlin("CET-1CEST,M3.5.0,M10.5.0/3");
    const auto at = [](unsigned month, unsigned day, unsigned hour, unsigned minute,
                       unsigned second) {
        return timestamp(make_utc_time(2026, month, day, hour, minute, second, 7'000).value(),
                         TimeFormat::local_offset);
    };
    EXPECT_EQ(at(3, 29, 0, 59, 59), "2026-03-29 01:59:59.007+01:00");
    EXPECT_EQ(at(3, 29, 1, 0, 0), "2026-03-29 03:00:00.007+02:00");
    // The hour that happens twice: only the offset tells the two apart.
    EXPECT_EQ(at(10, 25, 0, 59, 59), "2026-10-25 02:59:59.007+02:00");
    EXPECT_EQ(at(10, 25, 1, 0, 0), "2026-10-25 02:00:00.007+01:00");
    // Records need not come in order.
    EXPECT_EQ(at(3, 29, 0, 59, 59), "2026-03-29 01:59:59.007+01:00");
    // The date is the local one.
    EXPECT_EQ(at(12, 31, 23, 30, 0), "2027-01-01 00:30:00.007+01:00");
}

TEST(LogFormatTest, LocalTimeOfUnusualZones) {
    {
        const TimeZone nepal("<+0545>-5:45");
        EXPECT_EQ(timestamp(make_utc_time(2026, 5, 1, 20, 0).value(), TimeFormat::local_offset),
                  "2026-05-02 01:45:00.000+05:45");
    }
    {
        const TimeZone newfoundland("<-0330>3:30");
        EXPECT_EQ(timestamp(make_utc_time(2026, 5, 1, 2, 1).value(), TimeFormat::local_offset),
                  "2026-04-30 22:31:00.000-03:30");
    }
    {
        const TimeZone utc("UTC0");
        EXPECT_EQ(timestamp(make_utc_time(2026, 5, 1, 2, 2).value(), TimeFormat::local_offset),
                  "2026-05-01 02:02:00.000+00:00");
    }
}
#endif

// What the C library says about the same instant.
TEST(LogFormatTest, LocalTimeIsTheSystems) {
#if DEGITX_OS_WINDOWS
    if (sys::get_env("TZ")) {
        GTEST_SKIP() << "the C runtime takes TZ, which is not the zone of the system";
    }
#endif
    for (int day = 0; day < 365; ++day) {
        const UtcTime time = make_utc_time(2025, 1, 1, 12, 34, 56).value() +
                             std::chrono::days(day) + std::chrono::hours(day % 24);
        const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
        std::tm local{};
#if DEGITX_OS_WINDOWS
        ASSERT_EQ(::localtime_s(&local, &seconds), 0);
#else
        ASSERT_NE(::localtime_r(&seconds, &local), nullptr);
#endif
        std::string expected(64, '\0');
        expected.resize(
            std::strftime(expected.data(), expected.size(), "%Y-%m-%d %H:%M:%S.000", &local));
        ASSERT_EQ(timestamp(time, TimeFormat::local), expected);
    }
}

// In any zone the tests run in: the text with an offset is the instant it was made from.
TEST(LogFormatTest, LocalTimeWithOffsetIsUnambiguous) {
    const UtcTime start = make_utc_time(2026, 1, 1, 0, 0, 30, 250'000).value();
    for (int step = 0; step < 366 * 24 * 2; ++step) {
        const UtcTime time = start + (step * std::chrono::minutes(30));
        const std::string text = timestamp(time, TimeFormat::local_offset);
        const Result<UtcTime> parsed = parse_rfc3339(text);
        ASSERT_TRUE(parsed) << text;
        ASSERT_EQ(*parsed, time) << text;
        // The plain form is the same without the offset.
        ASSERT_EQ(timestamp(time, TimeFormat::local), text.substr(0, text.size() - 6));
    }
}

TEST(LogFormatTest, LocalTimeOnSeveralThreads) {
    const UtcTime start = make_utc_time(2026, 3, 1).value();
    std::vector<std::string> expected;
    expected.reserve(1000);
    for (int hour = 0; hour < 1000; ++hour) {
        expected.push_back(timestamp(start + std::chrono::hours(hour), TimeFormat::local_offset));
    }
    std::vector<test::JoiningThread> threads;
    threads.reserve(4);
    for (int thread = 0; thread < 4; ++thread) {
        threads.emplace_back([&expected, start] {
            for (int hour = 0; hour < 1000; ++hour) {
                EXPECT_EQ(timestamp(start + std::chrono::hours(hour), TimeFormat::local_offset),
                          expected[static_cast<std::size_t>(hour)]);
            }
        });
    }
}

TEST(LogFormatTest, LocalTimeInTheFarFutureAndPast) {
    for (const int year : {1602, 1969, 2100, 6052, 6054, 9998}) {
        const UtcTime time = make_utc_time(year, 7, 1, 12, 30).value();
        const std::string text = timestamp(time, TimeFormat::local_offset);
        const Result<UtcTime> parsed = parse_rfc3339(text);
        ASSERT_TRUE(parsed) << text;
        // Before standard time, offsets had seconds, which the text rounds away consistently.
        EXPECT_EQ(*parsed, time) << text;
    }
}

TEST(LogFormatTest, TimestampOutsideOfSaneYears) {
    EXPECT_EQ(timestamp(make_utc_time(12026, 1, 2).value(), TimeFormat::local_offset),
              "12026-01-02 00:00:00.000+00:00");
    EXPECT_EQ(timestamp(make_utc_time(1, 2, 3).value(), TimeFormat::local),
              "0001-02-03 00:00:00.000");
    EXPECT_FALSE(timestamp(UtcTime::max(), TimeFormat::local).empty());
    EXPECT_FALSE(timestamp(UtcTime::min(), TimeFormat::local).empty());
    EXPECT_EQ(timestamp(UtcTime{}, TimeFormat::none), "");
}

TEST(LogFormatTest, Timestamp) {
    std::string out;
    append_timestamp(out, make_utc_time(2026, 12, 13, 10, 15, 30, 123'999).value());
    EXPECT_EQ(out, "2026-12-13T10:15:30.123Z");
    out.clear();
    append_timestamp(out, make_utc_time(1, 2, 3).value());
    EXPECT_EQ(out, "0001-02-03T00:00:00.000Z");
}

TEST(LogFormatTest, PlainTextIsUnchanged) {
    EXPECT_EQ(escaped(""), "");
    EXPECT_EQ(escaped("connected to 192.0.2.1:443 {ok} \\ \"x\""),
              "connected to 192.0.2.1:443 {ok} \\ \"x\"");
    EXPECT_EQ(escaped("привет, € и 😀"), "привет, € и 😀");
}

TEST(LogFormatTest, ControlCharactersAreEscaped) {
    // A message cannot start a forged record on a new line...
    EXPECT_EQ(escaped("a\nb\r\nc\td"), "a\\nb\\r\\nc\\td");
    EXPECT_EQ(escaped("x\n2026-12-13T00:00:00.000Z ERROR [1] auth: fake"),
              "x\\n2026-12-13T00:00:00.000Z ERROR [1] auth: fake");
    // ...or drive a terminal.
    EXPECT_EQ(escaped("\x1b[31mred\x1b[0m"), "\\x1b[31mred\\x1b[0m");
    EXPECT_EQ(escaped(std::string_view("nul\0end", 7)), "nul\\x00end");
    EXPECT_EQ(escaped("\x7f\x01"), "\\x7f\\x01");
    EXPECT_EQ(escaped(std::string("\xc2\x9b") + "31m"), "\\u{9b}31m"); // C1 CSI
    EXPECT_EQ(escaped("\xc2\x85"), "\\u{85}");                         // C1 NEL
    EXPECT_EQ(escaped("\xc2\xa0"), "\xc2\xa0");                        // U+00A0 is not a control
}

TEST(LogFormatTest, InvalidUtf8IsReplaced) {
    EXPECT_EQ(escaped(std::string("a\xff") + "b"), std::string("a\xef\xbf\xbd") + "b");
    EXPECT_EQ(escaped("\xe2\x82"), "\xef\xbf\xbd"); // truncated sequence
    EXPECT_EQ(escaped("\xed\xa0\x80"), "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"); // surrogate
    EXPECT_TRUE(utf8_is_valid(escaped("\xc0\xaf\xf8\x88\x80\x80\x80")));
}

TEST(LogFormatTest, DefaultLine) {
    const Record info = sample(Level::info, "hello");
    EXPECT_EQ(line(info), timestamp(info.time, TimeFormat::local) + " INFO  [18244] net: hello\n");
    const LineFormat utc{.time = TimeFormat::utc};
    EXPECT_EQ(line(info, utc), "2026-12-13T10:15:30.123Z INFO  [18244] net: hello\n");
    EXPECT_EQ(line(sample(Level::error, "x"), utc),
              "2026-12-13T10:15:30.123Z ERROR [18244] net: x\n");
    EXPECT_EQ(line(sample(Level::warn, "a\nb"), utc),
              "2026-12-13T10:15:30.123Z WARN  [18244] net: a\\nb\n");
}

TEST(LogFormatTest, SelectedFields) {
    const Record record = sample(Level::debug, "m");
    constexpr TimeFormat kNone = TimeFormat::none;
    EXPECT_EQ(line(record, {.time = kNone, .level = false, .thread = false}), "net: m\n");
    EXPECT_EQ(line(record, {.time = kNone, .thread = false, .source = true}),
              "DEBUG net: m (socket.cpp:42)\n");
    EXPECT_EQ(
        line(record, {.time = kNone, .thread = false, .color = true, .category_color = false}),
        "\x1b[36mDEBUG\x1b[0m net: m\n");
    EXPECT_EQ(line(record, {.time = TimeFormat::utc,
                            .level = false,
                            .thread = false,
                            .color = true,
                            .category_color = false}),
              "\x1b[2m2026-12-13T10:15:30.123Z\x1b[0m net: m\n");
}

TEST(LogFormatTest, MultilineMessages) {
    const LineFormat format{
        .time = TimeFormat::none, .level = false, .thread = false, .multiline = true};
    const auto text = [&](std::string_view message) {
        return line(sample(Level::error, message), format);
    };
    EXPECT_EQ(text("one"), "net: one\n");
    EXPECT_EQ(text(""), "net: \n");
    EXPECT_EQ(text("failed:\na.slang(3): error\r\nb.slang(7): note"),
              "net: failed:\n    a.slang(3): error\n    b.slang(7): note\n");
    EXPECT_EQ(text("one\r\n\n"), "net: one\n"); // compilers end their output with a break
    EXPECT_EQ(text("\n\n"), "net: \n");
    EXPECT_EQ(text("a\n\nb"), "net: a\n    \n    b\n");
    // Everything else is escaped as before, and no line can pass for a record.
    EXPECT_EQ(text("a\rb\x1b[31m\nnet: forged"), "net: a\\rb\\x1b[31m\n    net: forged\n");
    LineFormat with_source = format;
    with_source.source = true;
    EXPECT_EQ(line(sample(Level::error, "a\nb\n"), with_source), "net: a\n    b (socket.cpp:42)\n");
}

// The escape sequence before the name of `category`, checked to be the only thing around it.
std::string color_of(const Category& category) {
    Record record = sample(Level::info, "m");
    record.category = &category;
    const std::string text =
        line(record, {.time = TimeFormat::none, .level = false, .thread = false, .color = true});
    const std::string rest = std::string(category.name()) + "\x1b[0m: m\n";
    EXPECT_TRUE(text.starts_with("\x1b[38;5;")) << text;
    EXPECT_TRUE(text.ends_with(rest)) << text;
    return text.substr(0, text.size() - rest.size());
}

TEST(LogFormatTest, CategoriesHaveColorsOfTheirOwn) {
    static constexpr Category kUdp{"rats.udp"};
    static constexpr Category kNode{"rats.node"};
    static constexpr Category kDht{"rats.dht"};
    static constexpr Category kSameName{"rats.dht"};
    static_assert(kDht.name_hash() == kSameName.name_hash());
    EXPECT_NE(color_of(kUdp), color_of(kNode));
    EXPECT_NE(color_of(kUdp), color_of(kDht));
    EXPECT_NE(color_of(kNode), color_of(kDht));
    EXPECT_EQ(color_of(kDht), color_of(kSameName));
    // Only where colors are on.
    Record record = sample(Level::info, "m");
    record.category = &kUdp;
    EXPECT_EQ(line(record, {.time = TimeFormat::none, .level = false, .thread = false}),
              "rats.udp: m\n");
}

TEST(LogFormatTest, LevelLabels) {
    EXPECT_EQ(level_label(Level::trace), "TRACE");
    EXPECT_EQ(level_label(Level::debug), "DEBUG");
    EXPECT_EQ(level_label(Level::info), "INFO");
    EXPECT_EQ(level_label(Level::warn), "WARN");
    EXPECT_EQ(level_label(Level::error), "ERROR");
    EXPECT_EQ(level_label(Level::off), "OFF");
}

} // namespace
} // namespace degitx::log
