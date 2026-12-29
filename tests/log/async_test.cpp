#include <degitx/core/assert.hpp>
#include <degitx/core/scope_exit.hpp>
#include <degitx/log/logger.hpp>
#include <degitx/sys/thread.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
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
#include "support/counting_resource.hpp"

namespace degitx::log {
namespace {

DEGITX_LOG_CATEGORY(kAsyncTest, "test.async");

using test::LogTest;

class AsyncTest : public LogTest {
protected:
    // Starts asynchronous delivery or fails the test.
    static AsyncLogging start(std::size_t capacity = 8192) {
        Result<AsyncLogging> async = AsyncLogging::start({.queue_capacity = capacity});
        EXPECT_TRUE(async) << async.error().message();
        return async ? std::move(*async) : AsyncLogging();
    }
};

TEST_F(AsyncTest, DeliversOnTheWorkerInOrder) {
    {
        AsyncLogging async = start();
        ASSERT_TRUE(async.running());
        for (int i = 0; i < 100; ++i) {
            DEGITX_LOG_INFO(kAsyncTest, "0 {}", i);
        }
        flush();
        EXPECT_EQ(sink().size(), 100U);
    }
    test::expect_sequences(sink().messages(), 1, 100, /*complete=*/true);
    const std::vector<test::CapturedRecord> records = sink().records();
    // The record names the thread that logged it, not the worker.
    EXPECT_EQ(records.front().thread_id, sys::current_thread_id());

    // Synchronous again.
    DEGITX_LOG_INFO(kAsyncTest, "0 100");
    EXPECT_EQ(sink().size(), 101U);
}

TEST_F(AsyncTest, StartIsExclusiveAndValidated) {
    AsyncLogging async = start();
    const Result<AsyncLogging> second = AsyncLogging::start();
    ASSERT_FALSE(second);
    EXPECT_EQ(second.error(), Errc::invalid_state);

    async.stop();
    EXPECT_FALSE(async.running());
    async.stop(); // idempotent

    EXPECT_EQ(AsyncLogging::start({.queue_capacity = 0}).error(), Errc::invalid_argument);
    EXPECT_EQ(AsyncLogging::start({.queue_capacity = std::size_t{1} << 30}).error(),
              Errc::invalid_argument);
    EXPECT_EQ(AsyncLogging::start({.long_messages = std::size_t{1} << 30}).error(),
              Errc::invalid_argument);
}

TEST_F(AsyncTest, MoveTransfersOwnership) {
    AsyncLogging first = start();
    AsyncLogging second = std::move(first);
    EXPECT_FALSE(first.running()); // NOLINT(bugprone-use-after-move): documented state
    EXPECT_TRUE(second.running());
    first = std::move(second);
    EXPECT_TRUE(first.running());
    {
        const AsyncLogging moved_from = std::move(second);
    } // destroying it stops nothing
    EXPECT_EQ(AsyncLogging::start().error(), Errc::invalid_state);
    first = AsyncLogging(); // assignment stops the running one
    AsyncLogging again = start();
    EXPECT_TRUE(again.running());
}

TEST_F(AsyncTest, ManyProducers) {
    constexpr int kThreads = 4;
    constexpr int kRecords = 5000;
    const std::uint64_t dropped = dropped_records();
    {
        AsyncLogging async = start(kThreads * kRecords);
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([t] {
                for (int i = 0; i < kRecords; ++i) {
                    DEGITX_LOG_INFO(kAsyncTest, "{} {}", t, i);
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
    }
    EXPECT_EQ(dropped_records(), dropped);
    test::expect_sequences(sink().messages(), kThreads, kRecords, /*complete=*/true);
}

TEST_F(AsyncTest, FullQueueDropsAndReports) {
    const std::uint64_t dropped = dropped_records();
    AsyncLogging async = start(4);
    sink().block();
    DEGITX_LOG_INFO(kAsyncTest, "first");
    sink().wait_until_writing(); // the worker is stuck in the sink with "first"
    for (int i = 0; i < 20; ++i) {
        DEGITX_LOG_INFO(kAsyncTest, "burst {}", i);
    }
    // Four fit the queue, the rest were dropped without waiting.
    EXPECT_EQ(dropped_records(), dropped + 16);
    sink().release();
    flush();

    const std::vector<std::string> messages = sink().messages();
    ASSERT_EQ(messages.size(), 6U) << ::testing::PrintToString(messages);
    EXPECT_EQ(messages[0], "first");
    EXPECT_EQ(messages[1], "burst 0");
    EXPECT_EQ(messages[4], "burst 3");
    EXPECT_EQ(messages[5], "16 log records dropped (queue full or logged from a sink)");
}

TEST_F(AsyncTest, FlushWaitsForDelivery) {
    AsyncLogging async = start();
    sink().block();
    DEGITX_LOG_INFO(kAsyncTest, "a");
    DEGITX_LOG_INFO(kAsyncTest, "b");
    sink().wait_until_writing();
    // A stuck sink: the deadline is honoured.
    const auto started = std::chrono::steady_clock::now();
    EXPECT_FALSE(flush(std::chrono::milliseconds(50)));
    EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(50));

    std::thread releaser([this] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        sink().release();
    });
    flush(); // returns only when both are delivered
    EXPECT_EQ(sink().messages(), (std::vector<std::string>{"a", "b"}));
    releaser.join();
    EXPECT_TRUE(flush(std::chrono::seconds(5)));
}

// Records logged after the call are not waited for: under constant logging a flush still ends.
TEST_F(AsyncTest, FlushEndsUnderConstantLogging) {
    const AsyncLogging async = start(256);
    std::atomic<bool> stop{false};
    std::thread producer([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            DEGITX_LOG_INFO(kAsyncTest, "again");
        }
    });
    int complete = 0;
    for (int i = 0; i < 20; ++i) {
        complete += flush(std::chrono::seconds(10)) ? 1 : 0;
    }
    stop = true;
    producer.join();
    EXPECT_EQ(complete, 20);
}

// Takes its time with every record, so that whoever delivers holds the lock nearly all the time.
class SlowSink final : public Sink {
public:
    void write(const Record& /*record*/) noexcept override {
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(5);
        while (std::chrono::steady_clock::now() < until) {
        }
        ++unflushed;
    }
    void flush() noexcept override { unflushed = 0; }

    int unflushed = 0;
};

// The same where the queue is always full and the delivery lock nearly always taken: neither may
// keep a flush from ending.
TEST_F(AsyncTest, FlushEndsUnderOverload) {
    clear_sinks();
    add_sink(std::make_shared<SlowSink>());
    AsyncLogging async = start(256);
    std::atomic<bool> stop{false};
    std::vector<std::thread> producers;
    for (int i = 0; i < 3; ++i) {
        producers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                DEGITX_LOG_INFO(kAsyncTest, "again");
            }
        });
    }
    const auto started = std::chrono::steady_clock::now();
    int complete = 0;
    for (int i = 0; i < 100; ++i) {
        complete += flush(std::chrono::seconds(10)) ? 1 : 0;
    }
    const auto asynchronous = std::chrono::steady_clock::now() - started;
    async.stop();
    for (int i = 0; i < 100; ++i) {
        complete += flush(std::chrono::seconds(10)) ? 1 : 0;
    }
    stop = true;
    for (std::thread& producer : producers) {
        producer.join();
    }
    EXPECT_EQ(complete, 200);
    // Three batches of a millisecond or two each, with room for a loaded machine.
    EXPECT_LT(asynchronous, std::chrono::seconds(20));
}

// flush() returns only after the sinks have been flushed, though the worker does it.
TEST_F(AsyncTest, FlushReachesTheSinks) {
    clear_sinks();
    const auto slow = std::make_shared<SlowSink>();
    add_sink(slow);
    AsyncLogging async = start(1024);
    for (int i = 0; i < 2000; ++i) {
        DEGITX_LOG_INFO(kAsyncTest, "one");
        flush();
        ASSERT_EQ(slow->unflushed, 0) << i; // nobody writes now
    }
}

TEST_F(AsyncTest, StopDeliversEverythingQueued) {
    AsyncLogging async = start(1024);
    sink().block();
    for (int i = 0; i < 200; ++i) {
        DEGITX_LOG_INFO(kAsyncTest, "0 {}", i);
    }
    std::thread releaser([this] {
        sink().wait_until_writing();
        sink().release();
    });
    async.stop();
    releaser.join();
    test::expect_sequences(sink().messages(), 1, 200, /*complete=*/true);
}

// dx's logger crashed or lost records when asynchronous mode was switched while threads logged.
TEST_F(AsyncTest, StartAndStopWhileLogging) {
    constexpr int kThreads = 3;
    constexpr int kRecords = 20000;
    const std::uint64_t dropped = dropped_records();
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t] {
            for (int i = 0; i < kRecords; ++i) {
                DEGITX_LOG_INFO(kAsyncTest, "{} {}", t, i);
            }
        });
    }
    for (int round = 0; round < 50; ++round) {
        AsyncLogging async = start(kThreads * kRecords);
        std::this_thread::yield();
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(dropped_records(), dropped);
    test::expect_sequences(sink().messages(), kThreads, kRecords, /*complete=*/true);
}

TEST_F(AsyncTest, LongMessagesSurviveTheQueue) {
    std::string cyrillic;
    for (int i = 0; i < 150; ++i) {
        cyrillic += "я"; // 300 bytes: beyond the inline slot, split nowhere
    }
    const std::string exact(192, 'x'); // exactly the inline size
    {
        AsyncLogging async = start();
        DEGITX_LOG_INFO(kAsyncTest, "{}", cyrillic);
        DEGITX_LOG_INFO(kAsyncTest, "{}", exact);
        DEGITX_LOG_INFO(kAsyncTest, "");
    }
    EXPECT_EQ(sink().messages(), (std::vector<std::string>{cyrillic, exact, ""}));
}

// Messages at the limits of a slot and of a block, with enough blocks, too few and none: where the
// text is kept must not show.
TEST_F(AsyncTest, LongMessagesWithAnyNumberOfBlocks) {
    std::vector<std::string> expected;
    for (int round = 0; round < 40; ++round) {
        for (const std::size_t size : {1U, 191U, 192U, 193U, 1023U, 1024U, 1025U, 5000U}) {
            expected.push_back(std::format("{}|", round) + std::string(size, 'x') + "|");
        }
    }
    for (const std::size_t blocks : {0U, 1U, 3U, 1000U}) {
        clear_sinks();
        const auto capture = std::make_shared<test::CaptureSink>();
        add_sink(capture);
        capture->block(); // the queue holds everything at once
        const Result<AsyncLogging> async = AsyncLogging::start({.long_messages = blocks});
        ASSERT_TRUE(async) << async.error().message();
        for (const std::string& message : expected) {
            DEGITX_LOG_INFO(kAsyncTest, "{}", message);
        }
        capture->release();
        flush();
        EXPECT_EQ(capture->messages(), expected) << blocks << " blocks";
    }
}

// Producers and the worker take and give back the same few blocks: a block handed to two messages
// at once would mix their texts.
TEST_F(AsyncTest, BlocksAreNeverShared) {
    struct Checking final : Sink {
        std::uint64_t mixed = 0;
        std::uint64_t count = 0;
        void write(const Record& record) noexcept override {
            if (record.category != &kAsyncTest) {
                return; // a drop report
            }
            ++count;
            const char first = record.message.front();
            mixed += record.message.find_first_not_of(first) == std::string_view::npos ? 0U : 1U;
        }
    };
    const auto checking = std::make_shared<Checking>();
    clear_sinks();
    add_sink(checking);
    constexpr int kThreads = 4;
    constexpr int kRecords = 20000;
    const std::uint64_t dropped = dropped_records();
    AsyncLogging async = AsyncLogging::start({.queue_capacity = 256, .long_messages = 4}).value();
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t] {
            const std::string text(static_cast<std::size_t>(200 + (t * 270)),
                                   static_cast<char>('a' + t));
            for (int i = 0; i < kRecords; ++i) {
                DEGITX_LOG_INFO(kAsyncTest, "{}", text);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    async.stop();
    EXPECT_EQ(checking->mixed, 0U);
    EXPECT_EQ(checking->count + (dropped_records() - dropped), std::uint64_t{kThreads} * kRecords);
}

TEST_F(AsyncTest, BuffersComeFromTheMemoryResource) {
    test::CountingResource memory;
    {
        const AsyncLogging async =
            AsyncLogging::start({.queue_capacity = 64, .long_messages = 16, .memory = &memory})
                .value();
        const int allocations = memory.allocations;
        // A slot of the queue is 256 bytes, on 32-bit targets a little less.
        EXPECT_GE(memory.bytes, (64 * 192) + (16 * 1024));
        for (int i = 0; i < 100; ++i) {
            DEGITX_LOG_INFO(kAsyncTest, "{}", std::string(500, 'x'));
            flush();
        }
        EXPECT_EQ(memory.allocations, allocations); // once, at the start
    }
    EXPECT_EQ(memory.bytes, 0);
    EXPECT_EQ(sink().size(), 100U);
}

TEST_F(AsyncTest, AssertHandlerFlushesTheQueue) {
    AsyncLogging async = start();
    const AssertFailure failure{
        .kind = AssertKind::unreachable,
        .expression = {},
        .message = "state 7",
        .location = std::source_location::current(),
    };
    assert_handler(failure);
    // Delivered before the handler returned (the process would abort right after).
    const std::vector<test::CapturedRecord> records = sink().records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].category, "degitx.assert");
    EXPECT_TRUE(records[0].message.starts_with("unreachable code reached - state 7 at "))
        << records[0].message;
}

// Regression: a producer that consumed the worker's sleep flag for a record the worker had
// already taken left it asleep with the flag cleared; no later record woke it, the queue
// filled up and flush() never returned. A fast sink makes the worker sleep and wake many
// times here.
TEST_F(AsyncTest, WorkerKeepsWakingUnderFastProducers) {
    struct Counting final : Sink {
        std::atomic<std::uint64_t> count{0};
        void write(const Record& record) noexcept override {
            if (record.category == &kAsyncTest) { // not the drop reports
                count.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    const auto counting = std::make_shared<Counting>();
    clear_sinks();
    add_sink(counting);
    // More threads than cores, in short bursts: producers get preempted between pushing and
    // checking the sleep flag, and the worker runs dry and sleeps between bursts.
    constexpr int kThreads = 32;
    constexpr int kRecords = 20000;
    const std::uint64_t dropped = dropped_records();
    detail::set_worker_spin_rounds(0); // sleep after every batch: the race window stays open
    const ScopeExit restore_spin{[] { detail::set_worker_spin_rounds(256); }};
    AsyncLogging async = start(1024);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([] {
            for (int i = 0; i < kRecords; ++i) {
                DEGITX_LOG_INFO(kAsyncTest, "{}", i);
                if (i % 8 == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    ASSERT_TRUE(flush(std::chrono::seconds(10)));
    // Every record is accounted for: delivered or (on a machine too slow) dropped.
    EXPECT_EQ(counting->count.load() + (dropped_records() - dropped),
              std::uint64_t{kThreads} * kRecords);
}

} // namespace
} // namespace degitx::log
