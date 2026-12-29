#include <degitx/core/array.hpp>
#include <degitx/core/pmr_allocator.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>
#include <support/tracked.hpp>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(disable : 4324) // padding from alignas is the point of the over-aligned test
#endif

namespace degitx {
namespace {

using test::CountingResource;
using test::ThrowingMoveTracked;
using test::Tracked;

template <class T, std::size_t N, class Alloc>
std::vector<int> values(const Array<T, N, Alloc>& v) {
    std::vector<int> out;
    for (const auto& e : v) {
        if constexpr (std::is_same_v<T, int>) {
            out.push_back(e);
        } else {
            out.push_back(e.value());
        }
    }
    return out;
}

class ArrayTest : public ::testing::Test {
protected:
    void SetUp() override {
        Tracked::reset();
        ThrowingMoveTracked::reset();
    }
    void TearDown() override {
        EXPECT_EQ(Tracked::counters.alive, 0) << "leaked or double-destroyed elements";
        EXPECT_EQ(ThrowingMoveTracked::counters.alive, 0);
    }
};

// --- Construction and storage --------------------------------------------------------------

TEST_F(ArrayTest, DefaultIsEmptyAndInline) {
    const Array<int, 4> v;
    EXPECT_TRUE(v.empty());
    EXPECT_EQ(v.size(), 0U);
    EXPECT_EQ(v.capacity(), 4U);
    EXPECT_TRUE(v.is_inline());
    EXPECT_EQ(v.begin(), v.end());
    EXPECT_EQ((Array<int, 4>::inline_capacity()), 4U);
}

TEST_F(ArrayTest, StaysInlineUpToNThenMovesToHeap) {
    Array<int, 4> v;
    for (int i = 0; i < 4; ++i) {
        v.push_back(i);
    }
    EXPECT_TRUE(v.is_inline());
    v.push_back(4);
    EXPECT_FALSE(v.is_inline());
    EXPECT_GE(v.capacity(), 8U);
    EXPECT_EQ(values(v), (std::vector<int>{0, 1, 2, 3, 4}));
}

TEST_F(ArrayTest, Constructors) {
    const Array<int, 2> counted(3);
    EXPECT_EQ(values(counted), (std::vector<int>{0, 0, 0}));

    const Array<int, 2> filled(3, 7);
    EXPECT_EQ(values(filled), (std::vector<int>{7, 7, 7}));

    const Array<int, 4> list{1, 2, 3};
    EXPECT_EQ(values(list), (std::vector<int>{1, 2, 3}));

    const std::vector<int> source{4, 5, 6, 7, 8};
    const Array<int, 2> ranged(source.begin(), source.end());
    EXPECT_EQ(values(ranged), source);

    std::istringstream input("9 10 11");
    const Array<int, 2> streamed(std::istream_iterator<int>{input}, std::istream_iterator<int>{});
    EXPECT_EQ(values(streamed), (std::vector<int>{9, 10, 11}));
}

TEST_F(ArrayTest, ConvertsToSpan) {
    Array<int, 4> v{1, 2, 3};
    const std::span<const int> view = v;
    EXPECT_EQ(view.size(), 3U);
    EXPECT_EQ(view.data(), v.data());
}

TEST_F(ArrayTest, OverAlignedElements) {
    struct alignas(64) Wide {
        int value = 0;
    };
    Array<Wide, 2> v(2);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(v.data()) % 64, 0U);
    v.resize(5);
    EXPECT_FALSE(v.is_inline());
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(v.data()) % 64, 0U);
}

// --- Copy and move -------------------------------------------------------------------------

static_assert(!std::is_copy_constructible_v<Array<int>>);
static_assert(!std::is_copy_assignable_v<Array<int, 4>>);
static_assert(std::is_nothrow_move_constructible_v<Array<ThrowingMoveTracked>>);
static_assert(!std::is_nothrow_move_constructible_v<Array<ThrowingMoveTracked, 2>>);

TEST_F(ArrayTest, CloneCopiesInlineAndHeap) {
    Array<Tracked, 2> inline_array;
    inline_array.emplace_back(1);
    Array<Tracked, 2> heap_array;
    for (int i = 0; i < 5; ++i) {
        heap_array.emplace_back(i);
    }

    const Array<Tracked, 2> a = inline_array.clone();
    const Array<Tracked, 2> b = heap_array.clone();
    EXPECT_TRUE(a.is_inline());
    EXPECT_EQ(values(a), (std::vector<int>{1}));
    EXPECT_EQ(b.capacity(), 5U);
    EXPECT_NE(b.data(), heap_array.data());
    EXPECT_EQ(values(b), values(heap_array));
    EXPECT_TRUE(Array<Tracked>().clone().empty());
}

TEST_F(ArrayTest, MoveFromHeapStealsTheBlock) {
    Array<Tracked, 2> source;
    for (int i = 0; i < 5; ++i) {
        source.emplace_back(i);
    }
    const Tracked* block = source.data();
    const int moves_before = Tracked::counters.moved;

    Array<Tracked, 2> target(std::move(source));
    EXPECT_EQ(target.data(), block);
    EXPECT_EQ(Tracked::counters.moved, moves_before);
    EXPECT_EQ(values(target), (std::vector<int>{0, 1, 2, 3, 4}));
    EXPECT_TRUE(source.empty()); // NOLINT(bugprone-use-after-move): moved-from state is specified
    EXPECT_TRUE(source.is_inline());

    Array<Tracked, 2> assigned;
    assigned.emplace_back(9);
    assigned = std::move(target);
    EXPECT_EQ(assigned.data(), block);
    EXPECT_TRUE(target.empty()); // NOLINT(bugprone-use-after-move)
}

TEST_F(ArrayTest, MoveFromInlineMovesElements) {
    Array<Tracked, 4> source;
    source.emplace_back(1);
    source.emplace_back(2);

    Array<Tracked, 4> target(std::move(source));
    EXPECT_TRUE(target.is_inline());
    EXPECT_EQ(values(target), (std::vector<int>{1, 2}));
    EXPECT_TRUE(source.empty()); // NOLINT(bugprone-use-after-move)

    // Into a heap-backed vector: the block is kept and reused.
    Array<Tracked, 4> heap;
    for (int i = 0; i < 6; ++i) {
        heap.emplace_back(i);
    }
    heap = std::move(target);
    EXPECT_FALSE(heap.is_inline());
    EXPECT_EQ(values(heap), (std::vector<int>{1, 2}));

    auto& self = heap;
    heap = std::move(self);
    EXPECT_EQ(values(heap), (std::vector<int>{1, 2}));
}

TEST_F(ArrayTest, MoveAssignmentNeedsNoElementAssignment) {
    struct Constant {
        const int value;
    };
    Array<Constant, 2> a;
    a.emplace_back(1);
    Array<Constant, 2> b;
    b.emplace_back(2);
    b.emplace_back(3);
    a = std::move(b);
    ASSERT_EQ(a.size(), 2U);
    EXPECT_EQ(a[1].value, 3);
}

TEST_F(ArrayTest, SwapAllStorageCombinations) {
    const auto make = [](int count, int base) {
        Array<Tracked, 3> v;
        for (int i = 0; i < count; ++i) {
            v.emplace_back(base + i);
        }
        return v;
    };
    for (const int left : {1, 5}) {
        for (const int right : {2, 6}) {
            auto a = make(left, 100);
            auto b = make(right, 200);
            const auto a_values = values(a);
            const auto b_values = values(b);
            swap(a, b);
            EXPECT_EQ(values(a), b_values);
            EXPECT_EQ(values(b), a_values);
        }
    }
}

TEST_F(ArrayTest, MoveOnlyElements) {
    Array<std::unique_ptr<int>, 2> v;
    for (int i = 0; i < 5; ++i) {
        v.push_back(std::make_unique<int>(i));
    }
    v.insert(v.begin() + 1, std::make_unique<int>(10));
    v.erase(v.begin());
    ASSERT_EQ(v.size(), 5U);
    EXPECT_EQ(*v[0], 10);
    EXPECT_EQ(*v[4], 4);

    auto moved = std::move(v);
    EXPECT_EQ(*moved.back(), 4);
    moved.resize(1);
    moved.shrink_to_fit();
    EXPECT_TRUE(moved.is_inline());
    EXPECT_EQ(*moved.front(), 10);
}

// --- Modifiers -----------------------------------------------------------------------------

TEST_F(ArrayTest, PushBackOfOwnElementDuringGrowth) {
    Array<std::string, 2> v{"first-long-enough-to-allocate", "second"};
    v.push_back(v[0]); // reallocates while the argument refers into the old block
    v.emplace_back(v.back());
    EXPECT_EQ(v[2], "first-long-enough-to-allocate");
    EXPECT_EQ(v[3], "first-long-enough-to-allocate");
}

// Elements that cannot throw take another way through growth than those above.
TEST_F(ArrayTest, NothrowElementsGrowFromTheirOwnElements) {
    Array<int> numbers;
    Array<std::unique_ptr<int>, 2> owners;
    for (int i = 0; i < 1000; ++i) {
        numbers.push_back(numbers.empty() ? 7 : numbers.front());
        const auto& added = owners.emplace_back(std::make_unique<int>(i));
        EXPECT_EQ(&added, &owners.back());
    }
    EXPECT_EQ(numbers, Array<int>(1000, 7));
    owners.shrink_to_fit();
    owners.push_back(std::move(owners.front())); // the argument is in the block that goes away
    EXPECT_EQ(owners.front(), nullptr);
    EXPECT_EQ(*owners.back(), 0);
    for (int i = 1; i < 1000; ++i) {
        EXPECT_EQ(*owners[static_cast<std::size_t>(i)], i);
    }
}

// Growth tells a block of the array's own from the inline storage by the capacity alone.
TEST_F(ArrayTest, GrowthReturnsEveryBlock) {
    CountingResource resource;
    using Small = Array<int, 2, PmrAllocator<int>>;
    const auto held = [](const Small& v) {
        return v.is_inline() ? 0 : static_cast<std::ptrdiff_t>(v.capacity() * sizeof(int));
    };
    {
        Small v(&resource);
        for (int i = 0; i < 100; ++i) {
            v.push_back(i);
            ASSERT_EQ(resource.bytes, held(v)) << "after element " << i;
        }
        v.resize(3);
        v.shrink_to_fit(); // the smallest block there is: one element more than fits inline
        ASSERT_EQ(v.capacity(), 3U);
        v.push_back(3);
        EXPECT_EQ(resource.bytes, held(v));
        EXPECT_EQ(values(v), (std::vector<int>{0, 1, 2, 3}));

        v.resize(2);
        v.shrink_to_fit();
        EXPECT_TRUE(v.is_inline());
        Small target(&resource);
        target.reserve(3);
        target = std::move(v); // inline elements in a block that was there already
        EXPECT_FALSE(target.is_inline());
        target.push_back(2);
        target.push_back(3); // full: grows
        EXPECT_EQ(resource.bytes, held(target));
        EXPECT_EQ(values(target), (std::vector<int>{0, 1, 2, 3}));
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST_F(ArrayTest, FailedAllocationLeavesTheArgumentAlone) {
    std::pmr::memory_resource* const none = std::pmr::null_memory_resource();
    Array<std::unique_ptr<int>, 1, PmrAllocator<std::unique_ptr<int>>> owners(none);
    owners.push_back(std::make_unique<int>(1));
    auto second = std::make_unique<int>(2);
    EXPECT_THROW(owners.push_back(std::move(second)), std::bad_alloc);
    ASSERT_NE(second, nullptr); // NOLINT(bugprone-use-after-move): it was not moved
    EXPECT_EQ(*second, 2);
    ASSERT_EQ(owners.size(), 1U);
    EXPECT_EQ(*owners.front(), 1);
}

TEST_F(ArrayTest, EmplaceInTheMiddle) {
    Array<Tracked, 8> v;
    for (int i = 0; i < 4; ++i) {
        v.emplace_back(i);
    }
    auto it = v.emplace(v.begin() + 1, 10);
    EXPECT_EQ(it, v.begin() + 1);
    EXPECT_EQ(values(v), (std::vector<int>{0, 10, 1, 2, 3}));

    it = v.insert(v.end(), Tracked{20});
    EXPECT_EQ(it, v.end() - 1);
    it = v.insert(v.begin(), v.back()); // the argument is an element that shifts
    EXPECT_EQ(it, v.begin());
    EXPECT_EQ(values(v), (std::vector<int>{20, 0, 10, 1, 2, 3, 20}));
}

TEST_F(ArrayTest, EmplaceInTheMiddleWhenFull) {
    Array<Tracked, 3> v;
    for (int i = 0; i < 3; ++i) {
        v.emplace_back(i);
    }
    const auto it = v.insert(v.begin() + 1, v[2]); // full: grows, argument refers to old block
    EXPECT_EQ(it, v.begin() + 1);
    EXPECT_FALSE(v.is_inline());
    EXPECT_EQ(values(v), (std::vector<int>{0, 2, 1, 2}));
}

TEST_F(ArrayTest, InsertCountAndRanges) {
    Array<int, 4> v{1, 2, 3};
    v.insert(v.begin() + 1, 2, v[2]); // aliasing value, no growth needed? (5 > 4: grows)
    EXPECT_EQ(values(v), (std::vector<int>{1, 3, 3, 2, 3}));
    v.insert(v.end(), 0, 9);
    EXPECT_EQ(v.size(), 5U);

    const std::vector<int> extra{7, 8};
    auto it = v.insert(v.begin(), extra.begin(), extra.end());
    EXPECT_EQ(it, v.begin());
    EXPECT_EQ(values(v), (std::vector<int>{7, 8, 1, 3, 3, 2, 3}));

    std::istringstream input("5 6");
    it = v.insert(v.begin() + 2, std::istream_iterator<int>{input}, std::istream_iterator<int>{});
    EXPECT_EQ(*it, 5);
    EXPECT_EQ(values(v), (std::vector<int>{7, 8, 5, 6, 1, 3, 3, 2, 3}));

    v.insert(v.end(), {0, -1});
    EXPECT_EQ(v.back(), -1);
}

TEST_F(ArrayTest, InsertCountWithinCapacityKeepsAliasedValue) {
    Array<Tracked, 8> v;
    v.emplace_back(1);
    v.emplace_back(2);
    v.insert(v.begin(), 3, v[1]);
    EXPECT_EQ(values(v), (std::vector<int>{2, 2, 2, 1, 2}));
}

TEST_F(ArrayTest, Erase) {
    Array<Tracked, 4> v;
    for (int i = 0; i < 6; ++i) {
        v.emplace_back(i);
    }
    auto it = v.erase(v.begin() + 1);
    EXPECT_EQ(it->value(), 2);
    it = v.erase(v.begin() + 1, v.begin() + 3);
    EXPECT_EQ(it->value(), 4);
    EXPECT_EQ(values(v), (std::vector<int>{0, 4, 5}));
    it = v.erase(v.begin(), v.begin());
    EXPECT_EQ(it, v.begin());
    it = v.erase(v.end() - 1);
    EXPECT_EQ(it, v.end());
    EXPECT_EQ(values(v), (std::vector<int>{0, 4}));
}

TEST_F(ArrayTest, FreeEraseAndEraseIf) {
    Array<int, 4> v{1, 2, 1, 3, 1};
    EXPECT_EQ(erase(v, 1), 3U);
    EXPECT_EQ(values(v), (std::vector<int>{2, 3}));
    EXPECT_EQ(erase_if(v, [](int x) { return x > 2; }), 1U);
    EXPECT_EQ(values(v), (std::vector<int>{2}));
}

TEST_F(ArrayTest, ResizeAndAssign) {
    Array<int, 2> v;
    v.resize(3);
    EXPECT_EQ(values(v), (std::vector<int>{0, 0, 0}));
    v.resize(5, 4);
    EXPECT_EQ(values(v), (std::vector<int>{0, 0, 0, 4, 4}));
    v.resize(1);
    EXPECT_EQ(values(v), (std::vector<int>{0}));
    v.resize(4, v[0]);
    EXPECT_EQ(values(v), (std::vector<int>{0, 0, 0, 0}));

    v.assign(2, 9);
    EXPECT_EQ(values(v), (std::vector<int>{9, 9}));
    v.assign(7, v[1]); // grows; the value refers into the vector
    EXPECT_EQ(values(v), (std::vector<int>(7, 9)));
    v.assign({1, 2});
    EXPECT_EQ(values(v), (std::vector<int>{1, 2}));
    const std::vector<int> longer{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    v.assign(longer.begin(), longer.end());
    EXPECT_EQ(values(v), longer);
    v = {5};
    EXPECT_EQ(values(v), (std::vector<int>{5}));
}

TEST_F(ArrayTest, AssignReusesElementsAndDestroysExtras) {
    Array<Tracked, 4> v;
    for (int i = 0; i < 4; ++i) {
        v.emplace_back(i);
    }
    const std::vector<Tracked> two{Tracked{7}, Tracked{8}};
    const int destroyed_before = Tracked::counters.destroyed;
    v.assign(two.begin(), two.end());
    EXPECT_EQ(values(v), (std::vector<int>{7, 8}));
    EXPECT_EQ(Tracked::counters.destroyed - destroyed_before, 2);
}

TEST_F(ArrayTest, AssignSpan) {
    const int values[] = {1, 2, 3, 4, 5, 6};
    Array<int, 2> a{9};
    a.assign(std::span<const int>(values)); // grows
    EXPECT_EQ(a, (Array<int, 2>{1, 2, 3, 4, 5, 6}));
    const int* const block = a.data();
    a.assign(std::span<const int>(a).subspan(2, 3)); // a part of itself, in place
    EXPECT_EQ(a, (Array<int, 2>{3, 4, 5}));
    a.assign(std::span<const int>(a)); // all of itself
    EXPECT_EQ(a, (Array<int, 2>{3, 4, 5}));
    EXPECT_EQ(a.data(), block);
    a.assign(std::span<const int>());
    EXPECT_TRUE(a.empty());

    Array<Tracked> tracked;
    for (int i = 0; i < 5; ++i) {
        tracked.emplace_back(i);
    }
    tracked.assign(std::span<const Tracked>(tracked).last(2));
    ASSERT_EQ(tracked.size(), 2U);
    EXPECT_EQ(tracked[0].value(), 3);
    EXPECT_EQ(tracked[1].value(), 4);
}

TEST_F(ArrayTest, ReserveAndShrinkToFit) {
    Array<int, 4> v{1, 2};
    v.reserve(3);
    EXPECT_TRUE(v.is_inline());
    v.reserve(10);
    EXPECT_EQ(v.capacity(), 10U);
    EXPECT_FALSE(v.is_inline());
    v.shrink_to_fit();
    EXPECT_TRUE(v.is_inline());
    EXPECT_EQ(values(v), (std::vector<int>{1, 2}));

    for (int i = 0; i < 20; ++i) {
        v.push_back(i);
    }
    v.resize(6);
    v.shrink_to_fit();
    EXPECT_EQ(v.capacity(), 6U);
    EXPECT_EQ(v.size(), 6U);
}

TEST_F(ArrayTest, ClearAndPopBackDestroyElements) {
    Array<Tracked, 2> v;
    for (int i = 0; i < 4; ++i) {
        v.emplace_back(i);
    }
    v.pop_back();
    EXPECT_EQ(Tracked::counters.alive, 3);
    v.clear();
    EXPECT_EQ(Tracked::counters.alive, 0);
    EXPECT_FALSE(v.is_inline()); // capacity is kept
}

TEST_F(ArrayTest, Comparison) {
    const Array<int, 2> a{1, 2, 3};
    const Array<int, 2> b{1, 2, 4};
    const Array<int, 2> c{1, 2};
    EXPECT_EQ(a, a);
    EXPECT_NE(a, b);
    EXPECT_TRUE(a < b);
    EXPECT_TRUE(c < a);
    const Array<int, 2> same{1, 2, 3};
    EXPECT_EQ(a <=> same, std::strong_ordering::equal);
}

TEST_F(ArrayTest, ReverseIteration) {
    const Array<int, 4> v{1, 2, 3};
    const std::vector<int> reversed(v.rbegin(), v.rend());
    EXPECT_EQ(reversed, (std::vector<int>{3, 2, 1}));
}

// --- Exception safety (regressions of the defects of ii's small_vector) -------------------------

TEST_F(ArrayTest, GrowthCopiesElementsWhoseMoveMayThrow) {
    Array<ThrowingMoveTracked, 2> v;
    v.emplace_back(1);
    v.emplace_back(2);
    const int moves_before = ThrowingMoveTracked::counters.moved;
    v.emplace_back(3); // grows: elements are copied, not moved
    EXPECT_EQ(ThrowingMoveTracked::counters.moved, moves_before);
    EXPECT_EQ(values(v), (std::vector<int>{1, 2, 3}));
}

TEST_F(ArrayTest, GrowthIsStrongWhenACopyThrows) {
    Array<ThrowingMoveTracked, 2> v;
    v.emplace_back(1);
    v.emplace_back(2);
    const ThrowingMoveTracked* block = v.data();
    ThrowingMoveTracked::counters.throw_after = 1; // the second relocation copy throws
    EXPECT_THROW(v.emplace_back(3), std::runtime_error);
    ThrowingMoveTracked::counters.throw_after = -1;
    EXPECT_EQ(v.data(), block);
    EXPECT_EQ(values(v), (std::vector<int>{1, 2}));
    EXPECT_EQ(ThrowingMoveTracked::counters.alive, 2); // the new element was destroyed too
}

TEST_F(ArrayTest, FailedElementConstructionLeavesVectorUnchanged) {
    Array<Tracked, 2> v;
    v.emplace_back(1);
    v.emplace_back(2);
    const Tracked extra{3};
    Tracked::counters.throw_after = 0;
    EXPECT_THROW(v.push_back(extra), std::runtime_error); // full: throws while growing
    EXPECT_THROW(v.insert(v.begin(), extra), std::runtime_error);
    Tracked::counters.throw_after = -1;
    EXPECT_EQ(values(v), (std::vector<int>{1, 2}));
    EXPECT_TRUE(v.is_inline());
}

TEST_F(ArrayTest, CloneThatThrowsDestroysCopiedElements) {
    Array<Tracked, 2> source;
    for (int i = 0; i < 4; ++i) {
        source.emplace_back(i);
    }
    Tracked::counters.throw_after = 2;
    EXPECT_THROW(static_cast<void>(source.clone()), std::runtime_error);
    Tracked::counters.throw_after = -1;
    EXPECT_EQ(Tracked::counters.alive, 4);
}

// --- Without inline storage ------------------------------------------------------------------

static_assert(sizeof(Array<int>) == 3 * sizeof(void*));
static_assert(sizeof(Array<int, 0, PmrAllocator<int>>) == 4 * sizeof(void*));

TEST_F(ArrayTest, HeapOnlyStartsWithoutABlock) {
    Array<int> a;
    EXPECT_EQ(a.data(), nullptr);
    EXPECT_EQ(a.capacity(), 0U);
    EXPECT_TRUE(a.is_inline());
    a.clear();
    a.shrink_to_fit();
    a.reserve(0);
    a.append({});
    a.insert(a.end(), 0, 1);
    a.erase(a.begin(), a.end());
    EXPECT_EQ(a.begin(), a.end());
    EXPECT_EQ(a, Array<int>());

    a.push_back(1);
    EXPECT_EQ(a.capacity(), 16U); // a cache line, not 1, 2, 4, 8
    EXPECT_FALSE(a.is_inline());
    a.clear();
    EXPECT_EQ(a.capacity(), 16U);
    a.shrink_to_fit();
    EXPECT_EQ(a.data(), nullptr);
}

TEST_F(ArrayTest, HeapOnlyMovesNeverTouchElements) {
    Array<ThrowingMoveTracked> a;
    for (int i = 0; i < 3; ++i) {
        a.emplace_back(i);
    }
    const auto* block = a.data();
    const int moved = ThrowingMoveTracked::counters.moved;
    Array<ThrowingMoveTracked> b = std::move(a);
    Array<ThrowingMoveTracked> c;
    c.emplace_back(9);
    swap(b, c);
    b = std::move(c);
    EXPECT_EQ(b.data(), block);
    EXPECT_EQ(ThrowingMoveTracked::counters.moved, moved);
    b = Array<ThrowingMoveTracked>(); // gives the block back
    EXPECT_EQ(b.capacity(), 0U);
}

// Trees: the element type is incomplete where the array is a member of it.
struct Node {
    int id = 0;
    Array<Node> children;
};
struct ResourceNode {
    explicit ResourceNode(std::pmr::memory_resource* resource) : children(resource) {}
    Array<ResourceNode, 0, PmrAllocator<ResourceNode>> children;
};
static_assert(std::is_nothrow_move_constructible_v<Node>);
static_assert(std::is_nothrow_move_assignable_v<Node>);
static_assert(!std::is_copy_constructible_v<Node>);

int sum_of_ids(const Node& node) {
    int sum = node.id;
    for (const Node& child : node.children) {
        sum += sum_of_ids(child);
    }
    return sum;
}

TEST_F(ArrayTest, ElementsMayHoldArraysOfTheirOwnType) {
    Node root{.id = 1, .children = {}};
    for (int i = 0; i < 20; ++i) { // grows, which moves whole subtrees
        Node& child = root.children.emplace_back(Node{.id = 10, .children = {}});
        child.children.push_back(Node{.id = 100, .children = {}});
    }
    EXPECT_EQ(sum_of_ids(root), 1 + (20 * 110));
    const Node* const block = root.children.data();
    Node moved = std::move(root);
    EXPECT_EQ(moved.children.data(), block);
    moved.children.erase(moved.children.begin(), moved.children.begin() + 15);
    moved.children.resize(6);
    EXPECT_EQ(sum_of_ids(moved), 1 + (5 * 110));

    CountingResource resource;
    {
        ResourceNode tree(&resource);
        tree.children.emplace_back(&resource).children.emplace_back(&resource);
        EXPECT_EQ(resource.allocations, 2);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST_F(ArrayTest, OwnElementsAsArgumentsDuringGrowth) {
    const std::string text = "long enough to live on the heap, not inside the string";
    Array<std::string> a;
    a.push_back(text);
    while (a.size() < a.capacity()) {
        a.push_back("x");
    }
    a.push_back(a[0]);
    EXPECT_EQ(a.back(), text);

    const std::size_t half = a.size();
    a.reserve(half); // no room: append reallocates while reading the old block
    a.shrink_to_fit();
    a.append(a);
    ASSERT_EQ(a.size(), 2 * half);
    EXPECT_EQ(a[0], text);
    EXPECT_EQ(a[half], text);
    EXPECT_EQ(a.back(), text);
    a.reserve(3 * half);
    a.append(std::span<const std::string>(a).first(half)); // with room
    EXPECT_EQ(a.size(), 3 * half);
    EXPECT_EQ(a.back(), text);
}

TEST_F(ArrayTest, AppendIsStrong) {
    Array<Tracked> a;
    a.emplace_back(1);
    a.shrink_to_fit();
    const std::vector<Tracked> more{Tracked{2}, Tracked{3}};
    Tracked::counters.throw_after = 1;
    EXPECT_THROW(a.append(more), std::runtime_error);
    Tracked::counters.throw_after = -1;
    EXPECT_EQ(values(a), (std::vector<int>{1}));
    a.append(more);
    EXPECT_EQ(values(a), (std::vector<int>{1, 2, 3}));
}

TEST_F(ArrayTest, EraseUnordered) {
    Array<Tracked> a;
    for (int i = 0; i < 4; ++i) {
        a.emplace_back(i);
    }
    EXPECT_EQ(a.erase_unordered(a.begin() + 1)->value(), 3);
    EXPECT_EQ(values(a), (std::vector<int>{0, 3, 2}));
    const auto after = a.erase_unordered(a.end() - 1);
    EXPECT_EQ(after, a.end());
    EXPECT_EQ(values(a), (std::vector<int>{0, 3}));
}

// --- Allocators ------------------------------------------------------------------------------

template <class T, std::size_t N = 0>
using ResourceArray = Array<T, N, PmrAllocator<T>>;

TEST_F(ArrayTest, NothingAllocatesWithinCapacity) {
    CountingResource resource;
    {
        ResourceArray<int> a(&resource);
        a.reserve(100);
        EXPECT_EQ(resource.allocations, 1);
        for (int frame = 0; frame < 50; ++frame) {
            a.clear();
            a.assign(20, frame);
            a.resize(40);
            a.append(a);
            a.insert(a.begin(), 10, a[3]);
            a.emplace(a.begin() + 5, 1);
            a.erase(a.begin(), a.begin() + 30);
            a.erase_unordered(a.begin());
            while (a.size() < 100) {
                a.push_back(a[0]);
            }
        }
        EXPECT_EQ(resource.allocations, 1);
        a.push_back(1);
        EXPECT_EQ(resource.allocations, 2);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST_F(ArrayTest, TheResourceTravelsWithTheMemory) {
    CountingResource left;
    CountingResource right;
    {
        ResourceArray<int> a({1, 2, 3}, &left);
        ResourceArray<int> b({4, 5}, &right);
        const int before = left.allocations + right.allocations;
        const int* block = b.data();
        a = std::move(b);
        EXPECT_EQ(a.data(), block);
        EXPECT_EQ(a.get_allocator().resource(), &right);
        EXPECT_EQ(left.bytes, 0);
        ResourceArray<int> c({6}, &left);
        swap(a, c);
        EXPECT_EQ(a.get_allocator().resource(), &left);
        EXPECT_EQ(values(c), (std::vector<int>{4, 5}));
        EXPECT_EQ(left.allocations + right.allocations, before + 1); // c alone

        const ResourceArray<int> d = c.clone(&left);
        EXPECT_EQ(d.get_allocator().resource(), &left);
        EXPECT_EQ(d, c);
    }
    EXPECT_EQ(left.bytes, 0);
    EXPECT_EQ(right.bytes, 0);
}

// Inline elements moved into an array that has a block from another resource: the block must go
// back to the resource it came from.
TEST_F(ArrayTest, InlineElementsAcrossResources) {
    CountingResource left;
    CountingResource right;
    {
        ResourceArray<int, 2> a({1, 2, 3}, &left);
        ResourceArray<int, 2> b({4}, &right);
        a = std::move(b);
        EXPECT_TRUE(a.is_inline());
        EXPECT_EQ(left.bytes, 0);
        a.assign({7, 8, 9});
        EXPECT_GT(right.bytes, 0);
        EXPECT_EQ(values(a), (std::vector<int>{7, 8, 9}));
    }
    EXPECT_EQ(left.bytes, 0);
    EXPECT_EQ(right.bytes, 0);
}

template <class A>
concept ResizesForOverwrite = requires(A& a) { a.resize_for_overwrite(1); };
static_assert(ResizesForOverwrite<Array<char, 4>>);
static_assert(!ResizesForOverwrite<Array<std::string>>);

TEST_F(ArrayTest, ResizeForOverwrite) {
    Array<unsigned char, 4> v{1, 2, 3};
    v.resize_for_overwrite(2);
    EXPECT_EQ(v.size(), 2U);
    EXPECT_EQ(v[1], 2);
    v.resize_for_overwrite(1000); // moves to the heap, keeps what was there
    ASSERT_EQ(v.size(), 1000U);
    EXPECT_EQ(v[0], 1);
    EXPECT_EQ(v[1], 2);
    std::ranges::fill(v, static_cast<unsigned char>(7));
    const unsigned char* const data = v.data();
    v.resize_for_overwrite(0);
    EXPECT_TRUE(v.empty());
    v.resize_for_overwrite(1000); // within the capacity: nothing moves
    EXPECT_EQ(v.data(), data);
}

TEST(ArrayDeathTest, SizeOverflowIsChecked) {
    Array<std::uint64_t, 2> v;
    EXPECT_DEATH_IF_SUPPORTED(v.reserve(v.max_size() + 1), "exceed max_size");
    v.push_back(1);
    EXPECT_DEATH_IF_SUPPORTED(v.resize(v.max_size() + 1), "size overflow");
    EXPECT_DEATH_IF_SUPPORTED(v.insert(v.end(), v.max_size(), 0), "size overflow");
}

#if DEGITX_ASSERTS_ENABLED
TEST(ArrayDeathTest, AccessOutOfRangeIsAsserted) {
    Array<int, 2> v{1};
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(v[1]), "index < size_");
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(v[7]), "index 7 is out of range, the size is");
    v.pop_back();
    EXPECT_DEATH_IF_SUPPORTED(v.pop_back(), "size_ > 0");
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(v.back()), "size_ > 0");
}
#endif

} // namespace
} // namespace degitx
