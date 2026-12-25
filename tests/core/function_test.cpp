#include <degitx/core/function_ref.hpp>
#include <degitx/core/inplace_function.hpp>

#include <gtest/gtest.h>
#include <support/tracked.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace degitx {
namespace {

int add_one(int x) {
    return x + 1;
}

struct Counter {
    int calls = 0;
    int operator()(int x) {
        ++calls;
        return x * 2;
    }
};

// At least pointer-sized: for a call through a member function pointer GCC 14 (-O2) emits the
// virtual-dispatch branch that reads a vtable pointer from the object and warns
// (-Warray-bounds) when the object is smaller, although the branch is never taken.
struct Box {
    std::int64_t value = 0;
    [[nodiscard]] int get() const { return static_cast<int>(value); }
};

struct ConstCallable {
    int operator()(int x) const { return x * 3; }
};

// --- FunctionRef ---------------------------------------------------------------------------

int apply(FunctionRef<int(int)> fn, int x) {
    return fn(x);
}

static_assert(sizeof(FunctionRef<void()>) == 2 * sizeof(void*));
static_assert(std::is_trivially_copyable_v<FunctionRef<void()>>);
static_assert(!std::is_default_constructible_v<FunctionRef<void()>>);
static_assert(!std::is_constructible_v<FunctionRef<void(int)>, int (*)(const char*)>);
static_assert(!std::is_constructible_v<FunctionRef<int()>, decltype([] {})>);
static_assert(std::is_constructible_v<FunctionRef<void()>, decltype([] { return 1; })>);

TEST(FunctionRefTest, CallsLambdasFunctorsAndFunctions) {
    int captured = 10;
    EXPECT_EQ(apply([&](int x) { return x + captured; }, 5), 15);
    EXPECT_EQ(apply(add_one, 5), 6);
    EXPECT_EQ(apply(&add_one, 5), 6);
    EXPECT_EQ(apply(ConstCallable{}, 5), 15);

    const ConstCallable const_callable;
    EXPECT_EQ(apply(const_callable, 2), 6);
}

TEST(FunctionRefTest, RefersToTheObjectNotACopy) {
    Counter counter;
    const FunctionRef<int(int)> ref = counter;
    EXPECT_EQ(ref(4), 8);
    EXPECT_EQ(ref(1), 2);
    EXPECT_EQ(counter.calls, 2);

    FunctionRef<int(int)> copy = ref;
    EXPECT_EQ(copy(3), 6);
    EXPECT_EQ(counter.calls, 3);
    copy = add_one; // reassigning to a function pointer is allowed
    EXPECT_EQ(copy(3), 4);
}

TEST(FunctionRefTest, ConvertsReturnAndDiscardsForVoid) {
    const auto returns_int = [] {
        return 42;
    };
    const FunctionRef<void()> discard = returns_int;
    discard();
    const auto returns_short = [](int x) {
        return static_cast<short>(x);
    };
    const FunctionRef<long(int)> widen = returns_short;
    EXPECT_EQ(widen(7), 7L);
}

TEST(FunctionRefTest, ForwardsArgumentsWithoutExtraCopies) {
    test::Tracked::reset();
    const auto by_value = [](test::Tracked t) {
        return t.value();
    };
    const FunctionRef<int(test::Tracked)> fn = by_value;
    EXPECT_EQ(fn(test::Tracked{5}), 5);
    EXPECT_EQ(test::Tracked::counters.copied, 0);
    EXPECT_LE(test::Tracked::counters.moved, 2); // into operator() and into the lambda

    auto take = [](std::unique_ptr<int> p) {
        return *p;
    };
    const FunctionRef<int(std::unique_ptr<int>)> move_only = take;
    EXPECT_EQ(move_only(std::make_unique<int>(9)), 9);

    std::string text = "abc";
    const auto append = [](std::string& s) {
        s += "d";
    };
    const FunctionRef<void(std::string&)> by_reference = append;
    by_reference(text);
    EXPECT_EQ(text, "abcd");
}

TEST(FunctionRefTest, MutableLambdaKeepsState) {
    auto counter = [n = 0]() mutable {
        return ++n;
    };
    const FunctionRef<int()> ref = counter;
    EXPECT_EQ(ref(), 1);
    EXPECT_EQ(ref(), 2);
    EXPECT_EQ(counter(), 3);
}

// --- InplaceFunction -----------------------------------------------------------------------

static_assert(sizeof(InplaceFunction<void()>) == 8 * sizeof(void*)); // a cache line on 64-bit
static_assert(std::is_nothrow_move_constructible_v<InplaceFunction<void()>>);
static_assert(!std::is_copy_constructible_v<InplaceFunction<void()>>);
static_assert(!std::is_constructible_v<InplaceFunction<int()>, decltype([] {})>);

// A class whose callbacks take a type that is only declared so far, often the class that owns it.
struct Later;
struct LaterCallbacks {
    InplaceFunction<int(Later&)> owned;
    InplaceFunction<int(const Later&, Later&&)> two;
    int call(FunctionRef<int(Later&)> ref, Later& later) {
        const int first = ref(later);
        return first + owned(later);
    }
};
struct Later {
    int value = 7;
};

TEST(InplaceFunctionTest, TakesReferencesToIncompleteTypes) {
    LaterCallbacks callbacks;
    callbacks.owned = [](Later& later) {
        return ++later.value;
    };
    callbacks.two = [](const Later& a, Later&& b) {
        return a.value + b.value;
    };
    Later later;
    EXPECT_EQ(callbacks.call([](Later& l) { return l.value; }, later), 7 + 8);
    EXPECT_EQ(later.value, 8);
    EXPECT_EQ(callbacks.two(later, Later{}), 15);
}

TEST(InplaceFunctionTest, EmptyByDefaultAndFromNull) {
    InplaceFunction<void()> a;
    EXPECT_FALSE(a);
    EXPECT_TRUE(a == nullptr);
    InplaceFunction<void()> b = nullptr;
    EXPECT_FALSE(b);
    void (*null_function)() = nullptr;
    InplaceFunction<void()> c = null_function;
    EXPECT_FALSE(c);
    int (Box::*null_member)() const = nullptr;
    InplaceFunction<int(const Box&)> d = null_member;
    EXPECT_FALSE(d);
}

TEST(InplaceFunctionTest, StoresAndCallsTargets) {
    InplaceFunction<int(int)> fn = [offset = 3](int x) {
        return x + offset;
    };
    EXPECT_TRUE(fn);
    EXPECT_EQ(fn(4), 7);

    fn = add_one;
    EXPECT_EQ(fn(4), 5);
    fn = Counter{};
    EXPECT_EQ(fn(4), 8);

    InplaceFunction<int(const Box&)> member = &Box::get;
    EXPECT_EQ(member(Box{4}), 4);
}

TEST(InplaceFunctionTest, MutableStateLivesInTheFunction) {
    InplaceFunction<int()> counter = [n = 0]() mutable {
        return ++n;
    };
    EXPECT_EQ(counter(), 1);
    EXPECT_EQ(counter(), 2);
    auto moved = std::move(counter);
    EXPECT_EQ(moved(), 3);
}

TEST(InplaceFunctionTest, MoveOnlyTargets) {
    InplaceFunction<int()> fn = [p = std::make_unique<int>(11)] {
        return *p;
    };
    EXPECT_EQ(fn(), 11);
    InplaceFunction<int(std::unique_ptr<int>)> sink = [](std::unique_ptr<int> p) {
        return *p;
    };
    EXPECT_EQ(sink(std::make_unique<int>(4)), 4);
}

TEST(InplaceFunctionTest, CapacityIsUsable) {
    std::array<char, kInplaceFunctionDefaultCapacity> payload{};
    payload.back() = 'z';
    InplaceFunction<char()> fn = [payload] {
        return payload.back();
    };
    EXPECT_EQ(fn(), 'z');

    std::array<char, 100> large{};
    large[99] = 'q';
    InplaceFunction<char(), 112> big = [large] {
        return large[99];
    };
    EXPECT_EQ(big(), 'q');
}

class InplaceFunctionLifetimeTest : public ::testing::Test {
protected:
    void SetUp() override { test::Tracked::reset(); }
    void TearDown() override { EXPECT_EQ(test::Tracked::counters.alive, 0); }
};

TEST_F(InplaceFunctionLifetimeTest, MoveTransfersAndDestroysTargets) {
    {
        InplaceFunction<int()> a = [t = test::Tracked{7}] {
            return t.value();
        };
        EXPECT_EQ(test::Tracked::counters.alive, 1);

        InplaceFunction<int()> b = std::move(a);
        EXPECT_FALSE(a); // NOLINT(bugprone-use-after-move): moved-from is specified empty
        EXPECT_EQ(b(), 7);
        EXPECT_EQ(test::Tracked::counters.alive, 1);

        InplaceFunction<int()> c = [t = test::Tracked{8}] {
            return t.value();
        };
        c = std::move(b); // destroys c's own target first
        EXPECT_EQ(c(), 7);
        EXPECT_EQ(test::Tracked::counters.alive, 1);

        auto& self = c;
        c = std::move(self);
        EXPECT_EQ(c(), 7);

        InplaceFunction<int()> d = [t = test::Tracked{9}] {
            return t.value();
        };
        swap(c, d);
        EXPECT_EQ(c(), 9);
        EXPECT_EQ(d(), 7);

        d = nullptr;
        EXPECT_FALSE(d);
        EXPECT_EQ(test::Tracked::counters.alive, 1);
        c.reset();
        EXPECT_EQ(test::Tracked::counters.alive, 0);
    }
}

TEST_F(InplaceFunctionLifetimeTest, NestsSmallerFunctions) {
    InplaceFunction<int(), 2 * sizeof(void*)> inner = [t = test::Tracked{3}] {
        return t.value();
    };
    InplaceFunction<int()> outer = std::move(inner);
    EXPECT_EQ(outer(), 3);
}

TEST(InplaceFunctionDeathTest, CallingEmptyIsChecked) {
    InplaceFunction<int(int)> fn;
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(fn(1)), "InplaceFunction is not empty");
    InplaceFunction<void()> moved_from = [] {
    };
    auto target = std::move(moved_from);
    EXPECT_DEATH_IF_SUPPORTED(moved_from(),
                              "InplaceFunction is not empty"); // NOLINT(bugprone-use-after-move)
}

} // namespace
} // namespace degitx
