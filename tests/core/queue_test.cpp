#include <degitx/core/cpu_relax.hpp>
#include <degitx/core/mpmc_queue.hpp>
#include <degitx/core/resource_allocator.hpp>
#include <degitx/core/spsc_queue.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace degitx {
namespace {

// Counts live instances across threads (the queues move elements between threads).
struct Live {
    static inline std::atomic<int> alive{0};

    explicit Live(int v) : value(v) { alive.fetch_add(1, std::memory_order_relaxed); }
    Live(const Live& other) : value(other.value) { alive.fetch_add(1, std::memory_order_relaxed); }
    Live(Live&& other) noexcept : value(other.value) {
        alive.fetch_add(1, std::memory_order_relaxed);
    }
    Live& operator=(const Live&) = default;
    Live& operator=(Live&&) noexcept = default;
    ~Live() { alive.fetch_sub(1, std::memory_order_relaxed); }

    int value;
};

// Construction from an int throws for negative values.
struct Picky {
    explicit Picky(int v) : value(v) {
        if (v < 0) {
            throw std::invalid_argument("negative");
        }
    }
    int value;
};

// Waits with a hint for the other side; yields so oversubscribed CI machines make progress.
void backoff(int& spins) {
    if (++spins < 64) {
        cpu_relax();
    } else {
        std::this_thread::yield();
    }
}

// --- Shared single-threaded behaviour --------------------------------------------------------

template <class Queue>
class QueueTest : public ::testing::Test {};

using QueueTypes = ::testing::Types<MpmcQueue<std::string>, SpscQueue<std::string>>;
TYPED_TEST_SUITE(QueueTest, QueueTypes);

TYPED_TEST(QueueTest, FifoUntilFullThenRejects) {
    TypeParam queue(4);
    EXPECT_EQ(queue.capacity(), 4U);
    EXPECT_EQ(queue.size_approx(), 0U);
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(queue.try_push(std::to_string(i)));
    }
    EXPECT_FALSE(queue.try_push("rejected"));
    EXPECT_FALSE(queue.try_emplace(std::size_t{3}, 'x'));
    EXPECT_EQ(queue.size_approx(), 4U);

    std::string out;
    EXPECT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, "0");
    EXPECT_TRUE(queue.try_emplace(std::size_t{2}, 'y'));
    for (const char* expected : {"1", "2", "3", "yy"}) {
        const std::optional<std::string> value = queue.try_pop();
        ASSERT_TRUE(value.has_value());
        EXPECT_EQ(*value, expected);
    }
    EXPECT_FALSE(queue.try_pop().has_value());
    EXPECT_FALSE(queue.try_pop(out));
}

TYPED_TEST(QueueTest, WrapsAroundManyLaps) {
    TypeParam queue(2);
    for (int i = 0; i < 1000; ++i) {
        ASSERT_TRUE(queue.try_push(std::to_string(i)));
        ASSERT_TRUE(queue.try_push(std::to_string(i + 1)));
        EXPECT_EQ(queue.try_pop(), std::to_string(i));
        EXPECT_EQ(queue.try_pop(), std::to_string(i + 1));
    }
}

TEST(MpmcQueueTest, CapacityIsRoundedUp) {
    EXPECT_EQ(MpmcQueue<int>(0).capacity(), 2U);
    EXPECT_EQ(MpmcQueue<int>(1).capacity(), 2U);
    EXPECT_EQ(MpmcQueue<int>(5).capacity(), 8U);
    EXPECT_EQ(MpmcQueue<int>(1024).capacity(), 1024U);
}

TEST(SpscQueueTest, CapacityIsRoundedUp) {
    EXPECT_EQ(SpscQueue<int>(0).capacity(), 1U);
    EXPECT_EQ(SpscQueue<int>(1).capacity(), 1U);
    EXPECT_EQ(SpscQueue<int>(3).capacity(), 4U);
    SpscQueue<int> single(1);
    EXPECT_TRUE(single.try_push(1));
    EXPECT_FALSE(single.try_push(2));
    EXPECT_EQ(single.try_pop(), 1);
    EXPECT_TRUE(single.try_push(3));
}

// One block at construction, from the resource given, and nothing more in use.
template <class Queue>
void uses_one_block() {
    test::CountingResource resource;
    {
        Queue queue(100, &resource);
        EXPECT_EQ(queue.capacity(), 128U);
        EXPECT_EQ(resource.allocations, 1);
        for (int lap = 0; lap < 5; ++lap) {
            for (int i = 0; i < 128; ++i) {
                ASSERT_TRUE(queue.try_push(i));
            }
            ASSERT_FALSE(queue.try_push(0));
            for (int i = 0; i < 128; ++i) {
                ASSERT_EQ(queue.try_pop(), i);
            }
        }
        EXPECT_EQ(resource.allocations, 1);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST(QueueAllocatorTest, OneBlockFromTheResource) {
    uses_one_block<MpmcQueue<int, ResourceAllocator<int>>>();
    uses_one_block<SpscQueue<int, ResourceAllocator<int>>>();
    static_assert(sizeof(SpscQueue<int>) <= sizeof(SpscQueue<int, ResourceAllocator<int>>));
}

TEST(QueueDeathTest, HugeCapacityIsChecked) {
    EXPECT_DEATH_IF_SUPPORTED(MpmcQueue<std::uint64_t>{SIZE_MAX / 2}, "too large");
    EXPECT_DEATH_IF_SUPPORTED(SpscQueue<std::uint64_t>{SIZE_MAX / 2}, "too large");
}

TEST(MpmcQueueTest, DestroysRemainingElements) {
    // Regression (dx BoundedQueue): only trivially copyable elements, never destroyed.
    Live::alive = 0;
    {
        MpmcQueue<Live> queue(8);
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(queue.try_emplace(i));
        }
        std::optional<Live> popped = queue.try_pop();
        ASSERT_TRUE(popped.has_value());
        EXPECT_EQ(popped->value, 0);
        EXPECT_EQ(Live::alive.load(), 5); // four queued plus `popped`
    }
    EXPECT_EQ(Live::alive.load(), 0);
}

TEST(SpscQueueTest, DestroysRemainingElements) {
    Live::alive = 0;
    {
        SpscQueue<Live> queue(8);
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(queue.try_emplace(i));
        }
        Live* head = queue.front();
        ASSERT_NE(head, nullptr);
        EXPECT_EQ(head->value, 0);
        queue.pop();
        EXPECT_EQ(Live::alive.load(), 4);
    }
    EXPECT_EQ(Live::alive.load(), 0);
}

TEST(MpmcQueueTest, ThrowingConstructionLeavesNoClaimedCell) {
    MpmcQueue<Picky> queue(2);
    EXPECT_THROW(static_cast<void>(queue.try_emplace(-1)), std::invalid_argument);
    EXPECT_TRUE(queue.try_emplace(1));
    EXPECT_TRUE(queue.try_emplace(2));
    EXPECT_EQ(queue.try_pop()->value, 1); // the failed push did not wedge a cell
    EXPECT_EQ(queue.try_pop()->value, 2);
}

TEST(SpscQueueTest, ThrowingConstructionLeavesQueueUnchanged) {
    SpscQueue<Picky> queue(2);
    EXPECT_TRUE(queue.try_emplace(1));
    EXPECT_THROW(static_cast<void>(queue.try_emplace(-1)), std::invalid_argument);
    EXPECT_EQ(queue.size_approx(), 1U);
    EXPECT_EQ(queue.try_pop()->value, 1);
    EXPECT_FALSE(queue.try_pop().has_value());
}

TEST(QueueMoveOnlyTest, MoveOnlyElements) {
    MpmcQueue<std::unique_ptr<int>> mpmc(4);
    ASSERT_TRUE(mpmc.try_push(std::make_unique<int>(1)));
    std::unique_ptr<int> out;
    ASSERT_TRUE(mpmc.try_pop(out));
    EXPECT_EQ(*out, 1);

    SpscQueue<std::unique_ptr<int>> spsc(4);
    ASSERT_TRUE(spsc.try_push(std::make_unique<int>(2)));
    EXPECT_EQ(**spsc.try_pop(), 2);
}

// --- Concurrency (run under TSan in CI) ------------------------------------------------------

constexpr int kItemsPerProducer = 20000;

TEST(MpmcQueueStressTest, EveryItemArrivesExactlyOnce) {
    constexpr int kProducers = 4;
    constexpr int kConsumers = 4;
    constexpr int kTotal = kProducers * kItemsPerProducer;
    MpmcQueue<Live> queue(64);
    Live::alive = 0;

    std::vector<std::atomic<int>> seen(kTotal);
    std::atomic<int> consumed{0};
    std::vector<std::thread> threads;
    for (int p = 0; p < kProducers; ++p) {
        threads.emplace_back([&queue, p] {
            for (int i = 0; i < kItemsPerProducer; ++i) {
                int spins = 0;
                while (!queue.try_emplace(p * kItemsPerProducer + i)) {
                    backoff(spins);
                }
            }
        });
    }
    for (int c = 0; c < kConsumers; ++c) {
        threads.emplace_back([&] {
            // Per producer, items must come out in the order they went in.
            std::vector<int> last(kProducers, -1);
            while (consumed.load(std::memory_order_relaxed) < kTotal) {
                std::optional<Live> item = queue.try_pop();
                if (!item) {
                    int spins = 0;
                    backoff(spins);
                    continue;
                }
                const int producer = item->value / kItemsPerProducer;
                EXPECT_GT(item->value, last[static_cast<std::size_t>(producer)]);
                last[static_cast<std::size_t>(producer)] = item->value;
                seen[static_cast<std::size_t>(item->value)].fetch_add(1, std::memory_order_relaxed);
                consumed.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    for (int i = 0; i < kTotal; ++i) {
        ASSERT_EQ(seen[static_cast<std::size_t>(i)].load(), 1) << "item " << i;
    }
    EXPECT_EQ(queue.size_approx(), 0U);
    EXPECT_EQ(Live::alive.load(), 0);
}

TEST(SpscQueueStressTest, OrderIsPreserved) {
    constexpr int kTotal = 4 * kItemsPerProducer;
    SpscQueue<std::string> queue(16);

    std::thread producer([&queue] {
        for (int i = 0; i < kTotal; ++i) {
            int spins = 0;
            while (!queue.try_push(std::to_string(i))) {
                backoff(spins);
            }
        }
    });

    int expected = 0;
    while (expected < kTotal) {
        std::string* head = queue.front();
        if (head == nullptr) {
            int spins = 0;
            backoff(spins);
            continue;
        }
        ASSERT_EQ(*head, std::to_string(expected));
        queue.pop();
        ++expected;
    }
    producer.join();
    EXPECT_EQ(queue.front(), nullptr);
}

} // namespace
} // namespace degitx
