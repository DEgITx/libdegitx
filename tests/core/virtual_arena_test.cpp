#include <degitx/core/array.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/memory.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/virtual_arena.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory_resource>
#include <new>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if DEGITX_ASAN_ENABLED
#include <sanitizer/asan_interface.h>
#endif

namespace degitx {
namespace {

constexpr std::size_t kKiB = 1024;
constexpr std::size_t kMiB = kKiB * kKiB;

static_assert(std::is_nothrow_move_constructible_v<VirtualArena>);
static_assert(!std::is_copy_constructible_v<VirtualArena>);

TEST(VirtualArenaTest, ReservesWithoutMemory) {
    const VirtualArena arena(64 * kMiB);
    EXPECT_GE(arena.reserved(), 64 * kMiB);
    EXPECT_EQ(arena.committed(), 0U);
    EXPECT_EQ(arena.used(), 0U);
    EXPECT_NE(arena.base(), nullptr);
}

TEST(VirtualArenaTest, HandsOutAlignedDistinctMemoryThatNeverMoves) {
    VirtualArena arena(4 * kMiB, 4 * kKiB);
    std::vector<std::span<unsigned char>> blocks;
    for (std::size_t i = 0; i < 2000; ++i) {
        const std::size_t size = i % 97;
        const std::size_t alignment = std::size_t{1} << (i % 9);
        void* const memory = arena.allocate(size, alignment);
        EXPECT_TRUE(is_aligned(memory, alignment));
        std::memset(memory, static_cast<int>(i % 251), size);
        blocks.emplace_back(static_cast<unsigned char*>(memory), size);
    }
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        for (const unsigned char byte : blocks[i]) {
            ASSERT_EQ(byte, i % 251) << i;
        }
        if (i > 0) {
            EXPECT_GT(blocks[i].data(), blocks[i - 1].data());
        }
    }
    EXPECT_GE(arena.committed(), arena.used());
    EXPECT_LE(arena.committed(), arena.used() + 8 * kKiB);
}

TEST(VirtualArenaTest, AlignsBeyondAPage) {
    VirtualArena arena(4 * kMiB);
    static_cast<void>(arena.allocate(1, 1));
    EXPECT_TRUE(is_aligned(arena.allocate(10, 256 * kKiB), 256 * kKiB));
}

TEST(VirtualArenaTest, KeepsItsMemoryOverResets) {
    VirtualArena arena(16 * kMiB);
    void* const first = arena.allocate(100, 8);
    static_cast<void>(arena.allocate(3 * kMiB, 8));
    const std::size_t committed = arena.committed();
    for (std::size_t round = 1; round < 20; ++round) {
        arena.reset();
        EXPECT_EQ(arena.used(), 0U);
        // Other sizes in another order, up to the same total.
        static_cast<void>(arena.allocate(round * 100 * kKiB, 8));
        static_cast<void>(arena.allocate(100 * kKiB, 64));
        EXPECT_EQ(arena.committed(), committed);
    }
    arena.reset();
    EXPECT_EQ(arena.allocate(100, 8), first);
    EXPECT_GE(arena.peak(), 3 * kMiB);
}

TEST(VirtualArenaTest, TrimGivesMemoryBack) {
    VirtualArena arena(16 * kMiB);
    auto* const kept = static_cast<int*>(arena.allocate(sizeof(int), alignof(int)));
    *kept = 42;
    const VirtualArena::Marker marker = arena.marker();
    std::memset(arena.allocate(4 * kMiB), 0xAB, 4 * kMiB);
    arena.rewind(marker);
    arena.trim();
    EXPECT_LE(arena.committed(), 64 * kKiB);
    EXPECT_EQ(*kept, 42);
    arena.trim(); // nothing more to give
    // The pages come back zeroed.
    const std::span<unsigned char> again =
        arena_array_for_overwrite<unsigned char>(arena, 4 * kMiB);
    EXPECT_EQ(again[2 * kMiB], 0);
    again[4 * kMiB - 1] = 1;
    arena.reset();
    arena.trim();
    EXPECT_EQ(arena.committed(), 0U);
}

TEST(VirtualArenaTest, RefusesWhatDoesNotFit) {
    VirtualArena arena(64 * kKiB);
    const std::size_t size = arena.reserved();
    EXPECT_EQ(arena.try_allocate(size + 1, 1), nullptr);
    EXPECT_EQ(arena.try_allocate(SIZE_MAX, 1), nullptr);
    EXPECT_EQ(arena.try_allocate(SIZE_MAX, 4096), nullptr);
    EXPECT_THROW(static_cast<void>(arena.allocate(size + 1, 1)), std::bad_alloc);
    EXPECT_EQ(arena.used(), 0U);
    void* const all = arena.try_allocate(size, 1);
    ASSERT_NE(all, nullptr);
    std::memset(all, 1, size);
    EXPECT_EQ(arena.try_allocate(0, 1), nullptr); // full: not even an empty request
    arena.deallocate(all, size, 1);
    EXPECT_NE(arena.try_allocate(1, 1), nullptr);
}

TEST(VirtualArenaTest, FailsCleanlyWithoutAReservation) {
    VirtualArena none;
    EXPECT_EQ(none.reserved(), 0U);
    EXPECT_EQ(none.try_allocate(1), nullptr);
    EXPECT_FALSE(none.owns(&none));
    none.reset();
    none.trim();
    VirtualArena refused(SIZE_MAX - 5);
    EXPECT_EQ(refused.reserved(), 0U);
    EXPECT_EQ(refused.try_allocate(1), nullptr);
}

TEST(VirtualArenaTest, TakesBackOnlyTheLastBlock) {
    VirtualArena arena(kMiB);
    void* const a = arena.allocate(32, 8);
    void* const b = arena.allocate(32, 8);
    const std::size_t used = arena.used();
    arena.deallocate(a, 32, 8);
    EXPECT_EQ(arena.used(), used);
    arena.deallocate(b, 32, 8);
    EXPECT_EQ(arena.used(), used - 32);
    EXPECT_EQ(arena.allocate(32, 8), b);
}

TEST(VirtualArenaTest, ScopesNest) {
    VirtualArena arena(kMiB);
    static_cast<void>(arena.allocate(8, 8));
    {
        const ArenaScope outer(arena);
        static_cast<void>(arena.allocate(100, 8));
        const std::size_t used = arena.used();
        {
            const ArenaScope inner(arena);
            static_cast<void>(arena.allocate(5000, 8));
        }
        EXPECT_EQ(arena.used(), used);
    }
    EXPECT_EQ(arena.used(), 8U);
}

TEST(VirtualArenaTest, RewindToAMarkerAboveTheTopDoesNothing) {
    VirtualArena arena(kMiB);
    void* const last = arena.allocate(64, 8);
    const VirtualArena::Marker marker = arena.marker();
    arena.deallocate(last, 64, 8); // now below the marker
    arena.rewind(marker);
    EXPECT_EQ(arena.used(), 0U);
}

TEST(VirtualArenaTest, OwnsWhatItHandedOut) {
    VirtualArena arena(kMiB);
    const auto* const memory = static_cast<const std::byte*>(arena.allocate(16, 16));
    EXPECT_TRUE(arena.owns(memory));
    EXPECT_TRUE(arena.owns(memory + 15));
    EXPECT_FALSE(arena.owns(memory + 16));
    EXPECT_FALSE(arena.owns(&arena));
    EXPECT_FALSE(arena.owns(nullptr));
    arena.reset();
    EXPECT_FALSE(arena.owns(memory));
}

TEST(VirtualArenaTest, MovingLeavesTheMemoryInPlace) {
    VirtualArena arena(kMiB);
    auto* const value = arena_create<int>(arena, 7);
    VirtualArena moved(std::move(arena));
    EXPECT_EQ(*value, 7);
    EXPECT_TRUE(moved.owns(value));
    EXPECT_EQ(arena.reserved(), 0U); // NOLINT(bugprone-use-after-move): empty
    EXPECT_EQ(arena.try_allocate(1), nullptr);
    VirtualArena target(2 * kMiB);
    static_cast<void>(target.allocate(100));
    target = std::move(moved);
    EXPECT_TRUE(target.owns(value));
    EXPECT_EQ(*value, 7);
}

TEST(VirtualArenaTest, WorksAsAMemoryResource) {
    VirtualArena arena(4 * kMiB);
    std::pmr::memory_resource& resource = arena;
    EXPECT_TRUE(is_aligned(resource.allocate(10, 128), 128));
    EXPECT_THROW(static_cast<void>(resource.allocate(8 * kMiB)), std::bad_alloc);
    std::pmr::vector<std::pmr::string> names(&arena);
    Array<int, 0, PmrAllocator<int>> numbers(&arena);
    for (int i = 0; i < 1000; ++i) {
        names.emplace_back("a name that does not fit into the string itself");
        numbers.push_back(i);
    }
    EXPECT_EQ(names[999].size(), 47U);
    EXPECT_EQ(numbers[999], 999);
    EXPECT_TRUE(arena.owns(numbers.data()));
}

template <class Arena>
class ArenaHelpersTest : public testing::Test {};
// Tags, not the arenas themselves: GTest takes the typeid of its type parameters, and the shared
// library does not export the type_info of the arenas (ADR 0020).
struct UseMonotonicArena {
    using Arena = MonotonicArena;
};
struct UseVirtualArena {
    using Arena = VirtualArena;
};
using Arenas = testing::Types<UseMonotonicArena, UseVirtualArena>;
TYPED_TEST_SUITE(ArenaHelpersTest, Arenas);

TYPED_TEST(ArenaHelpersTest, CreateObjectsAndArrays) {
    struct Node {
        int value;
        Node* next;
    };
    typename TypeParam::Arena arena(std::size_t{1} << 16U);
    std::memset(arena_array_for_overwrite<char>(arena, 1000).data(), 0xFF, 1000);
    arena.reset();
    const std::span<int> zeros = arena_array<int>(arena, 200);
    ASSERT_EQ(zeros.size(), 200U);
    for (const int zero : zeros) {
        ASSERT_EQ(zero, 0);
    }
    Node* const node = arena_create<Node>(arena, Node{.value = 5, .next = nullptr});
    EXPECT_EQ(node->value, 5);
    EXPECT_TRUE(is_aligned(node, alignof(Node)));
    const std::size_t used = arena.used();
    EXPECT_TRUE(arena_array<int>(arena, 0).empty());
    EXPECT_EQ(arena.used(), used);
}

TEST(VirtualArenaDeathTest, ArraySizeOverflowIsChecked) {
    VirtualArena arena(kMiB);
    EXPECT_DEATH_IF_SUPPORTED(
        static_cast<void>(arena_array_for_overwrite<std::uint64_t>(arena, SIZE_MAX / 4)),
        "overflow");
}

#if DEGITX_ASAN_ENABLED
TEST(VirtualArenaTest, FreedMemoryIsPoisonedUnderAsan) {
    VirtualArena arena(kMiB);
    auto* const kept = static_cast<std::byte*>(arena.allocate(64, 64));
    const VirtualArena::Marker marker = arena.marker();
    auto* const freed = static_cast<std::byte*>(arena.allocate(64, 64));
    EXPECT_FALSE(__asan_address_is_poisoned(freed));
    EXPECT_TRUE(__asan_address_is_poisoned(freed + 64)); // committed, never handed out
    arena.rewind(marker);
    EXPECT_TRUE(__asan_address_is_poisoned(freed));
    EXPECT_FALSE(__asan_address_is_poisoned(kept));
    auto* const again = static_cast<std::byte*>(arena.allocate(64, 64));
    EXPECT_FALSE(__asan_address_is_poisoned(again));
    arena.deallocate(again, 64, 64);
    EXPECT_TRUE(__asan_address_is_poisoned(again));
}
#endif

} // namespace
} // namespace degitx
