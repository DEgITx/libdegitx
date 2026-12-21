#include <degitx/core/platform.hpp>
#include <degitx/core/strings.hpp>
#include <degitx/log/logger.hpp>
#include <degitx/log/sinks.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/thread.hpp>

#include <gtest/gtest.h>
#include <support/temp_dir.hpp>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace degitx::log {
namespace {

DEGITX_LOG_CATEGORY(kSinkTest, "test.sinks");

using test::fs_path;
using test::TempDir;

Record record(std::string_view message, Level level = Level::info) {
    return Record{
        .level = level,
        .category = &kSinkTest,
        .time = utc_now(),
        .thread_id = 7,
        .message = message,
        .file = __FILE__,
        .line = static_cast<std::uint32_t>(__LINE__),
    };
}

std::string read(const std::string& path) {
    Result<std::string> text = sys::read_file(path);
    return text ? std::move(*text) : std::string("<missing>");
}

std::vector<std::string> lines(std::string_view text) {
    std::vector<std::string> result;
    for (const std::string_view line : split(text, '\n')) {
        if (!line.empty()) {
            result.emplace_back(line);
        }
    }
    return result;
}

bool exists(const std::string& path) {
    return std::filesystem::exists(fs_path(path));
}

TEST(FileSinkTest, AppendsLinesOnFlush) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    Result<std::shared_ptr<Sink>> sink = file_sink(path, {.format = {.color = true}});
    ASSERT_TRUE(sink) << sink.error().message();
    (*sink)->write(record("one"));
    (*sink)->write(record("two\nlines", Level::error));
    EXPECT_EQ(read(path), ""); // buffered until the batch ends
    (*sink)->flush();
    const std::vector<std::string> written = lines(read(path));
    ASSERT_EQ(written.size(), 2U);
    EXPECT_TRUE(written[0].ends_with(" INFO  [7] test.sinks: one")) << written[0];
    EXPECT_TRUE(written[1].ends_with(" ERROR [7] test.sinks: two\\nlines")) << written[1];
    EXPECT_EQ(written[0].find('\x1b'), std::string::npos); // never colors in files
}

TEST(FileSinkTest, TimeIsLocalUnlessChosenOtherwise) {
    const TempDir dir;
    const Record one = record("one");
    const auto written = [&](const std::string& path, const FileOptions& options) {
        Result<std::shared_ptr<Sink>> sink = file_sink(path, options);
        EXPECT_TRUE(sink);
        (*sink)->write(one);
        (*sink)->flush();
        return read(path);
    };
    const auto expected = [&](TimeFormat format) {
        std::string line;
        append_timestamp(line, one.time, format);
        return line + " INFO  [7] test.sinks: one\n";
    };
    EXPECT_EQ(written(dir.file("default.log"), {}), expected(TimeFormat::local));
    EXPECT_EQ(written(dir.file("offset.log"), {.format = {.time = TimeFormat::local_offset}}),
              expected(TimeFormat::local_offset));
}

TEST(FileSinkTest, ReopeningAppends) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    for (const std::string_view message : {"first run", "second run"}) {
        Result<std::shared_ptr<Sink>> sink = file_sink(path);
        ASSERT_TRUE(sink);
        (*sink)->write(record(message));
        (*sink)->flush();
    }
    const std::vector<std::string> written = lines(read(path));
    ASSERT_EQ(written.size(), 2U);
    EXPECT_TRUE(written[1].ends_with("second run"));
}

TEST(FileSinkTest, RotatesBySize) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    const LineFormat bare{.time = TimeFormat::none, .level = false, .thread = false};
    // Every line is "test.sinks: NN\n" (15 bytes): four fit in 64 bytes.
    Result<std::shared_ptr<Sink>> sink =
        file_sink(path, {.max_size = 64, .max_files = 2, .format = bare});
    ASSERT_TRUE(sink);
    for (int i = 10; i < 30; ++i) {
        (*sink)->write(record(std::to_string(i)));
        if (i % 3 == 0) {
            (*sink)->flush(); // batches of different sizes
        }
    }
    (*sink)->flush();
    // Files of four lines: 10-13, ..., 26-29; the two newest rotated ones are kept.
    EXPECT_EQ(lines(read(path)), (std::vector<std::string>{"test.sinks: 26", "test.sinks: 27",
                                                           "test.sinks: 28", "test.sinks: 29"}));
    EXPECT_EQ(lines(read(path + ".1")).front(), "test.sinks: 22");
    EXPECT_EQ(lines(read(path + ".2")).front(), "test.sinks: 18");
    EXPECT_FALSE(exists(path + ".3"));
    EXPECT_EQ(dir.count(), 3U);
}

TEST(FileSinkTest, LongLineIsWrittenWhole) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    Result<std::shared_ptr<Sink>> sink = file_sink(path, {.max_size = 32, .max_files = 1});
    ASSERT_TRUE(sink);
    const std::string long_message(100, 'x');
    (*sink)->write(record(long_message));
    (*sink)->write(record("next"));
    (*sink)->flush();
    EXPECT_TRUE(lines(read(path)).at(0).ends_with("next"));
    EXPECT_TRUE(lines(read(path + ".1")).at(0).ends_with(long_message));
}

TEST(FileSinkTest, NoHistoryTruncates) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    const LineFormat bare{.time = TimeFormat::none, .level = false, .thread = false};
    Result<std::shared_ptr<Sink>> sink =
        file_sink(path, {.max_size = 40, .max_files = 0, .format = bare});
    ASSERT_TRUE(sink);
    for (int i = 10; i < 20; ++i) {
        (*sink)->write(record(std::to_string(i)));
    }
    (*sink)->flush();
    EXPECT_EQ(lines(read(path)), (std::vector<std::string>{"test.sinks: 18", "test.sinks: 19"}));
    EXPECT_EQ(dir.count(), 1U);
}

TEST(FileSinkTest, RotateOnOpen) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    ASSERT_TRUE(sys::write_file(path, "previous run\n"));
    Result<std::shared_ptr<Sink>> sink = file_sink(path, {.rotate_on_open = true});
    ASSERT_TRUE(sink);
    EXPECT_EQ(read(path), "");
    EXPECT_EQ(read(path + ".1"), "previous run\n");
    // An empty file is not rotated.
    Result<std::shared_ptr<Sink>> again = file_sink(path, {.rotate_on_open = true});
    ASSERT_TRUE(again);
    EXPECT_EQ(read(path + ".1"), "previous run\n");
}

TEST(FileSinkTest, OpenErrors) {
    const TempDir dir;
    const Result<std::shared_ptr<Sink>> missing_dir = file_sink(dir.file("no/such/app.log"));
    ASSERT_FALSE(missing_dir);
    EXPECT_EQ(missing_dir.error(), Errc::not_found);
    EXPECT_NE(missing_dir.error().message().find("app.log"), std::string::npos);
    EXPECT_EQ(file_sink(std::string_view("a\0b", 3)).error(), Errc::invalid_argument);
}

TEST(FileSinkTest, ThroughTheLogger) {
    const TempDir dir;
    const std::string path = dir.file("app.log");
    {
        Result<std::shared_ptr<Sink>> sink = file_sink(path);
        ASSERT_TRUE(sink);
        clear_sinks();
        add_sink(*sink);
        Result<AsyncLogging> async = AsyncLogging::start();
        ASSERT_TRUE(async);
        for (int i = 0; i < 1000; ++i) {
            DEGITX_LOG_WARN(kSinkTest, "record {}", i);
        }
    }
    clear_sinks();
    const std::vector<std::string> written = lines(read(path));
    ASSERT_EQ(written.size(), 1000U);
    EXPECT_TRUE(written.back().ends_with("WARN  [" + std::to_string(sys::current_thread_id()) +
                                         "] test.sinks: record 999"))
        << written.back();
}

TEST(ConsoleSinkTest, WritesWithoutFailing) {
    const std::shared_ptr<Sink> sink = console_sink({.color = ColorMode::never});
    ASSERT_NE(sink, nullptr);
    sink->write(record("console sink test: plain"));
    const std::shared_ptr<Sink> colored =
        console_sink({.stream = ConsoleStream::standard_output, .color = ColorMode::always});
    colored->write(record("console sink test: colored, юникод", Level::warn));
    sink->flush();
    colored->flush();
}

TEST(PlatformSinkTest, AvailableWhereTheFacilityExists) {
    const Result<std::shared_ptr<Sink>> logcat = logcat_sink("degitx_test");
    const Result<std::shared_ptr<Sink>> os_log = os_log_sink("com.degitx.test");
    const Result<std::shared_ptr<Sink>> debug_output = debug_output_sink();
    EXPECT_EQ(logcat.has_value(), DEGITX_OS_ANDROID == 1);
    EXPECT_EQ(os_log.has_value(), DEGITX_OS_APPLE == 1);
    EXPECT_EQ(debug_output.has_value(), DEGITX_OS_WINDOWS == 1);
    for (const Result<std::shared_ptr<Sink>>* sink : {&logcat, &os_log, &debug_output}) {
        if (*sink) {
            (**sink)->write(record("platform sink test"));
            (**sink)->write(record("escaped\x1b[0m\nline", Level::error));
            (**sink)->flush();
        } else {
            EXPECT_EQ(sink->error(), Errc::unsupported);
        }
    }
    if constexpr (DEGITX_OS_ANDROID == 1) {
        EXPECT_EQ(logcat_sink("").error(), Errc::invalid_argument);
    }
    if constexpr (DEGITX_OS_APPLE == 1) {
        EXPECT_EQ(os_log_sink("").error(), Errc::invalid_argument);
    }
}

} // namespace
} // namespace degitx::log
