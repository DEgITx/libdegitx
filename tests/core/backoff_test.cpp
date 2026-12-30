#include <degitx/core/backoff.hpp>
#include <degitx/core/random.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>

namespace degitx {
namespace {

using namespace std::chrono_literals;

TEST(BackoffTest, DoublesUpToTheLimit) {
    Backoff backoff({.initial = 1s, .max = 30s});
    for (const auto expected : {1s, 2s, 4s, 8s, 16s, 30s, 30s, 30s}) {
        EXPECT_EQ(backoff.next(), expected);
    }
    EXPECT_EQ(backoff.attempts(), 8U);
}

TEST(BackoffTest, ResetStartsOver) {
    Backoff backoff({.initial = 10ms, .max = 1s});
    EXPECT_EQ(backoff.next(), 10ms);
    EXPECT_EQ(backoff.next(), 20ms);
    backoff.reset();
    EXPECT_EQ(backoff.attempts(), 0U);
    EXPECT_EQ(backoff.next(), 10ms);
}

TEST(BackoffTest, LimitIsReachedExactly) {
    Backoff backoff({.initial = 1s, .max = 4s});
    EXPECT_EQ(backoff.next(), 1s);
    EXPECT_EQ(backoff.next(), 2s);
    EXPECT_EQ(backoff.next(), 4s);
    EXPECT_EQ(backoff.next(), 4s);
}

TEST(BackoffTest, FactorOfOneAndEqualLimitsStayConstant) {
    Backoff constant({.initial = 5s, .max = 60s, .factor = 1.0});
    Backoff capped({.initial = 5s, .max = 5s});
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(constant.next(), 5s);
        EXPECT_EQ(capped.next(), 5s);
    }
}

TEST(BackoffTest, DoesNotOverflow) {
    constexpr auto kForever = (std::chrono::nanoseconds::max)();
    Backoff backoff({.initial = 1ns, .max = kForever, .factor = 1000.0});
    std::chrono::nanoseconds previous = 0ns;
    for (int i = 0; i < 100; ++i) {
        const std::chrono::nanoseconds pause = backoff.next();
        ASSERT_GE(pause, previous);
        previous = pause;
    }
    EXPECT_EQ(previous, kForever);
}

TEST(BackoffTest, JitterOnlyShortensAndCoversItsRange) {
    Xoshiro256PlusPlus rng(42);
    std::chrono::nanoseconds shortest = 1h;
    std::chrono::nanoseconds longest = 0ns;
    for (int i = 0; i < 10'000; ++i) {
        Backoff backoff({.initial = 1s, .max = 30s, .jitter = 0.5});
        const std::chrono::nanoseconds pause = backoff.next(rng);
        ASSERT_GE(pause, 500ms);
        ASSERT_LE(pause, 1s);
        shortest = (std::min)(shortest, pause);
        longest = (std::max)(longest, pause);
    }
    EXPECT_LT(shortest, 510ms);
    EXPECT_GT(longest, 990ms);
}

TEST(BackoffTest, FullJitterNeverReturnsZero) {
    Xoshiro256PlusPlus rng(7);
    Backoff backoff({.initial = 1ns, .max = 1ns, .jitter = 1.0});
    for (int i = 0; i < 1000; ++i) {
        ASSERT_EQ(backoff.next(rng), 1ns);
    }
}

TEST(BackoffTest, WorksInConstantExpressions) {
    constexpr auto kThird = [] {
        Backoff backoff({.initial = 1s, .max = 30s, .factor = 3.0});
        backoff.next();
        backoff.next();
        return backoff.next();
    }();
    static_assert(kThird == 9s);
}

TEST(BackoffDeathTest, RejectsNonsense) {
    EXPECT_DEATH_IF_SUPPORTED(Backoff({.initial = 0s}), "Backoff");
    EXPECT_DEATH_IF_SUPPORTED(Backoff({.initial = 2s, .max = 1s}), "Backoff");
    EXPECT_DEATH_IF_SUPPORTED(Backoff({.factor = 0.5}), "factor");
    EXPECT_DEATH_IF_SUPPORTED(Backoff({.jitter = 1.5}), "jitter");
}

} // namespace
} // namespace degitx
