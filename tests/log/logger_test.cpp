#include <degitx/core/assert.hpp>
#include <degitx/log/logger.hpp>
#include <degitx/sys/thread.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <source_location>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "log/capture_sink.hpp"
#include "log/sequence.hpp"

namespace degitx::log {
namespace {

DEGITX_LOG_CATEGORY(kLogTest, "test.logger");

using test::CaptureSink;
using test::LogTest;

int g_evaluations = 0;

int counted(int value) {
    ++g_evaluations;
    return value;
}

using LoggerTest = LogTest;

TEST_F(LoggerTest, DisabledStatementsDoNotEvaluateArguments) {
    g_evaluations = 0;
    DEGITX_LOG_DEBUG(kLogTest, "value {}", counted(1));
    DEGITX_LOG_TRACE(kLogTest, "value {}", counted(2));
    EXPECT_EQ(g_evaluations, 0);
    EXPECT_EQ(sink().size(), 0U);

    DEGITX_LOG_INFO(kLogTest, "value {}", counted(3));
    EXPECT_EQ(g_evaluations, 1);
    kLogTest.set_level(Level::off);
    DEGITX_LOG_ERROR(kLogTest, "value {}", counted(4));
    EXPECT_EQ(g_evaluations, 1);
    EXPECT_EQ(sink().messages(), std::vector<std::string>{"value 3"});
}

TEST_F(LoggerTest, RecordFields) {
    ASSERT_TRUE(set_levels("trace"));
    const UtcTime before = utc_now();
    const std::uint32_t line = std::source_location::current().line() + 1;
    DEGITX_LOG_WARN(kLogTest, "{} + {} = {}", 2, 2.5, std::string("4.5"));
    const UtcTime after = utc_now();

    const std::vector<test::CapturedRecord> records = sink().records();
    ASSERT_EQ(records.size(), 1U);
    const test::CapturedRecord& record = records[0];
    EXPECT_EQ(record.level, Level::warn);
    EXPECT_EQ(record.category, "test.logger");
    EXPECT_EQ(record.message, "2 + 2.5 = 4.5");
    EXPECT_EQ(record.thread_id, sys::current_thread_id());
    EXPECT_TRUE(record.file.ends_with("logger_test.cpp")) << record.file;
    EXPECT_EQ(record.line, line);
    EXPECT_GE(record.time, before);
    EXPECT_LE(record.time, after);
}

TEST_F(LoggerTest, EveryLevelMacro) {
    ASSERT_TRUE(set_levels("trace"));
    DEGITX_LOG_TRACE(kLogTest, "t");
    DEGITX_LOG_DEBUG(kLogTest, "d");
    DEGITX_LOG_INFO(kLogTest, "i");
    DEGITX_LOG_WARN(kLogTest, "w");
    DEGITX_LOG_ERROR(kLogTest, "e");
    DEGITX_LOG(kLogTest, Level::off, "never"); // "off" is not a record level
    const std::vector<test::CapturedRecord> records = sink().records();
    ASSERT_EQ(records.size(), 5U);
    EXPECT_EQ(records[0].level, Level::trace);
    EXPECT_EQ(records[4].level, Level::error);
}

TEST_F(LoggerTest, LongMessagesAreKeptWhole) {
    const std::string long_text(5000, 'x');
    const std::string cyrillic = [] {
        std::string text;
        for (int i = 0; i < 700; ++i) {
            text += "я";
        }
        return text;
    }();
    DEGITX_LOG_INFO(kLogTest, "{}|{}", long_text, cyrillic);
    EXPECT_EQ(sink().messages(), std::vector<std::string>{long_text + "|" + cyrillic});
}

// Around the size of the stack buffer: what does not fit is formatted a second time.
TEST_F(LoggerTest, MessagesAtTheLimitOfTheStackBuffer) {
    std::vector<std::string> expected;
    for (const std::size_t size : {0U, 1U, 1023U, 1024U, 1025U, 5000U}) {
        std::string text(size, 'x');
        if (!text.empty()) {
            text.back() = 'z';
        }
        DEGITX_LOG_INFO(kLogTest, "{}", text);
        expected.push_back(std::move(text));
    }
    EXPECT_EQ(sink().messages(), expected);
}

TEST_F(LoggerTest, RuntimeFormatErrorsAreReported) {
    const int width = -1; // valid type, invalid value: only detectable at run time
    DEGITX_LOG_INFO(kLogTest, "[{:{}}]", "x", width);
    const std::vector<std::string> messages = sink().messages();
    ASSERT_EQ(messages.size(), 1U);
    EXPECT_TRUE(messages[0].starts_with("<format error: ")) << messages[0];
    EXPECT_TRUE(messages[0].ends_with("[{:{}}]")) << messages[0];
}

TEST_F(LoggerTest, SinksAreAddedOnceAndRemoved) {
    auto second = std::make_shared<CaptureSink>();
    add_sink(second);
    add_sink(second);
    add_sink(nullptr);
    DEGITX_LOG_INFO(kLogTest, "both");
    EXPECT_EQ(second->size(), 1U);
    EXPECT_EQ(sink().size(), 1U);

    EXPECT_TRUE(remove_sink(*second));
    EXPECT_FALSE(remove_sink(*second));
    DEGITX_LOG_INFO(kLogTest, "first only");
    EXPECT_EQ(second->size(), 1U);
    EXPECT_EQ(sink().size(), 2U);

    clear_sinks();
    DEGITX_LOG_INFO(kLogTest, "nobody");
    EXPECT_EQ(sink().size(), 2U);
}

TEST_F(LoggerTest, SinksAreFlushedAfterEveryRecordAndOnFlush) {
    DEGITX_LOG_INFO(kLogTest, "a");
    DEGITX_LOG_INFO(kLogTest, "b");
    const int after_records = sink().flushes();
    EXPECT_GE(after_records, 2);
    flush();
    EXPECT_EQ(sink().flushes(), after_records + 1);
    EXPECT_TRUE(flush(std::chrono::milliseconds(100)));
}

TEST_F(LoggerTest, RecordsFromInsideASinkAreDroppedAndReported) {
    const std::uint64_t dropped = dropped_records();
    bool flushed_inside = true;
    sink().on_write([&](const Record& record) {
        if (record.message == "outer") {
            DEGITX_LOG_ERROR(kLogTest, "inner"); // would recurse into this sink
            flushed_inside = flush(std::chrono::milliseconds(10));
        }
    });
    DEGITX_LOG_INFO(kLogTest, "outer");
    EXPECT_EQ(dropped_records(), dropped + 1);
    EXPECT_FALSE(flushed_inside);

    const std::vector<test::CapturedRecord> records = sink().records();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].message, "outer");
    EXPECT_EQ(records[1].level, Level::warn);
    EXPECT_EQ(records[1].category, "degitx.log");
    EXPECT_EQ(records[1].message, "1 log records dropped (queue full or logged from a sink)");
}

TEST_F(LoggerTest, ConcurrentLoggingKeepsPerThreadOrder) {
    constexpr int kThreads = 4;
    constexpr int kRecords = 500;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t] {
            for (int i = 0; i < kRecords; ++i) {
                DEGITX_LOG_INFO(kLogTest, "{} {}", t, i);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    test::expect_sequences(sink().messages(), kThreads, kRecords, /*complete=*/true);
}

TEST_F(LoggerTest, SinksChangeWhileLogging) {
    std::atomic<bool> stop{false};
    std::thread producer([&] {
        int i = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            DEGITX_LOG_INFO(kLogTest, "{}", i++);
        }
    });
    while (sink().size() == 0) { // the producer is running
        std::this_thread::yield();
    }
    for (int round = 0; round < 200; ++round) {
        auto extra = std::make_shared<CaptureSink>();
        add_sink(extra);
        EXPECT_TRUE(remove_sink(*extra));
        const std::size_t seen = extra->size();
        std::this_thread::yield();
        // Once remove_sink returns the sink is never called again.
        EXPECT_EQ(extra->size(), seen);
    }
    stop = true;
    producer.join();
}

TEST_F(LoggerTest, AssertHandlerLogsTheFailure) {
    const AssertFailure failure{
        .kind = AssertKind::check,
        .expression = "x > 0",
        .message = "x is -1",
        .location = std::source_location::current(),
    };
    assert_handler(failure);
    const std::vector<test::CapturedRecord> records = sink().records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].level, Level::error);
    EXPECT_EQ(records[0].category, "degitx.assert");
    EXPECT_TRUE(records[0].message.starts_with("check failed: x > 0 - x is -1 at "))
        << records[0].message;
    EXPECT_NE(records[0].message.find("logger_test.cpp"), std::string::npos);
}

TEST_F(LoggerTest, AssertHandlerFallsBackToStderr) {
    clear_sinks();
    const AssertFailure failure{
        .kind = AssertKind::assertion,
        .expression = "ready",
        .message = {},
        .location = std::source_location::current(),
    };
    ::testing::internal::CaptureStderr();
    assert_handler(failure);
    const std::string output = ::testing::internal::GetCapturedStderr();
    EXPECT_NE(output.find("assertion"), std::string::npos) << output;
    EXPECT_NE(output.find("ready"), std::string::npos) << output;
}

TEST(LoggerDeathTest, SinksMustNotChangeSinks) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH_IF_SUPPORTED(
        {
            auto sink = std::make_shared<CaptureSink>();
            sink->on_write([](const Record&) { clear_sinks(); });
            add_sink(sink);
            DEGITX_LOG_ERROR(kLogTest, "boom");
        },
        "clear_sinks called from a sink");
}

} // namespace
} // namespace degitx::log
