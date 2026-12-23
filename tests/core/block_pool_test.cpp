#include <degitx/core/block_pool.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/memory.hpp>
#include <degitx/core/random.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory_resource>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#if DEGITX_ASAN_ENABLED
#include <sanitizer/asan_interface.h>
#endif

namespace degitx {
namespace {

using test::CountingResource;

TEST(BlockPoolTest, HandsOutDistinctAlignedBlocksInAddressOrder) {
    for (const std::size_t alignment : {1U, 8U, 16U, 64U, 4096U}) {
        SCOPED_TRACE(alignment);
        CountingResource upstream;
        {
            BlockPool pool({.block_size = 40, .block_alignment = alignment, .blocks_per_chunk = 7},
                           &upstream);
            EXPECT_EQ(upstream.allocations, 0); // nothing until the first block
            std::vector<unsigned char*> blocks;
            for (int i = 0; i < 50; ++i) {
                blocks.push_back(static_cast<unsigned char*>(pool.allocate_block()));
                EXPECT_TRUE(is_aligned(blocks.back(), alignment));
                std::memset(blocks.back(), i, pool.block_size());
                if (i % 7 != 0) {
                    EXPECT_EQ(blocks[blocks.size() - 1],
                              blocks[blocks.size() - 2] + pool.block_size());
                }
            }
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                EXPECT_EQ(blocks[i][0], i);
                EXPECT_EQ(blocks[i][pool.block_size() - 1], i);
            }
            EXPECT_EQ(pool.live_blocks(), 50U);
            EXPECT_EQ(pool.capacity(), 56U);
            EXPECT_EQ(upstream.allocations, 8);
            EXPECT_EQ(static_cast<std::size_t>(upstream.bytes), pool.chunk_bytes());
        }
        EXPECT_EQ(upstream.bytes, 0); // with the blocks that were not returned
    }
}

TEST(BlockPoolTest, ReusesReturnedBlocks) {
    CountingResource upstream;
    BlockPool pool({.block_size = 24, .blocks_per_chunk = 100}, &upstream);
    Xoshiro256PlusPlus rng(3);
    std::vector<void*> live;
    for (int step = 0; step < 20000; ++step) {
        if (live.size() < 100 && (live.empty() || uniform_below(rng, 2) == 0)) {
            void* const block = pool.allocate_block();
            std::memset(block, 0xCD, 24);
            live.push_back(block);
        } else {
            const auto index = static_cast<std::size_t>(uniform_below(rng, live.size()));
            std::swap(live[index], live.back());
            pool.deallocate_block(live.back());
            live.pop_back();
        }
        ASSERT_EQ(pool.live_blocks(), live.size());
    }
    EXPECT_EQ(upstream.allocations, 1);
    EXPECT_EQ(std::set<void*>(live.begin(), live.end()).size(), live.size());
}

TEST(BlockPoolTest, ReserveIsEnough) {
    CountingResource upstream;
    BlockPool pool({.block_size = 16, .blocks_per_chunk = 8}, &upstream);
    std::set<void*> blocks{pool.allocate_block(), pool.allocate_block()};
    pool.reserve(5); // there is room already
    EXPECT_EQ(upstream.allocations, 1);
    pool.reserve(1000);
    EXPECT_EQ(upstream.allocations, 2);
    EXPECT_EQ(pool.capacity(), 1000U);
    while (blocks.size() < 1000) {
        ASSERT_TRUE(blocks.insert(pool.allocate_block()).second);
    }
    EXPECT_EQ(upstream.allocations, 2); // the rest of the first chunk was not lost
    static_cast<void>(pool.allocate_block());
    EXPECT_EQ(upstream.allocations, 3);
}

TEST(BlockPoolTest, ServesNodeContainers) {
    CountingResource upstream;
    {
        BlockPool pool({.block_size = 64, .blocks_per_chunk = 512}, &upstream);
        std::pmr::list<std::uint64_t> list(&pool);
        for (int round = 0; round < 10; ++round) {
            for (std::uint64_t i = 0; i < 500; ++i) {
                list.push_back(i);
            }
            list.clear();
        }
        EXPECT_EQ(upstream.allocations, 1);
        // The bucket array does not fit a block and comes from upstream.
        std::pmr::unordered_map<int, int> map(&pool);
        for (int i = 0; i < 400; ++i) {
            map.emplace(i, i);
        }
        EXPECT_EQ(map.at(399), 399);
        EXPECT_GT(upstream.allocations, 1);
    }
    EXPECT_EQ(upstream.bytes, 0);
}

TEST(BlockPoolTest, RoundsSmallBlocksUp) {
    const BlockPool pool({.block_size = 1, .block_alignment = 1});
    EXPECT_GE(pool.block_size(), sizeof(void*));
    EXPECT_TRUE(pool.is_equal(pool));
    const BlockPool other({.block_size = 1});
    EXPECT_FALSE(pool.is_equal(other));
}

TEST(BlockPoolDeathTest, ChecksItsOptions) {
    EXPECT_DEATH_IF_SUPPORTED(BlockPool({.block_size = 0}), "block size");
    EXPECT_DEATH_IF_SUPPORTED(BlockPool({.block_size = 8, .block_alignment = 3}), "power of two");
    EXPECT_DEATH_IF_SUPPORTED(BlockPool({.block_size = 8, .blocks_per_chunk = 0}), "no blocks");
    BlockPool pool({.block_size = 1024});
    EXPECT_DEATH_IF_SUPPORTED(pool.reserve(SIZE_MAX / 1024), "blocks of");
}

#if DEGITX_ASAN_ENABLED
TEST(BlockPoolTest, FreeBlocksArePoisonedUnderAsan) {
    BlockPool pool({.block_size = 64, .blocks_per_chunk = 4});
    auto* const block = static_cast<std::byte*>(pool.allocate_block());
    EXPECT_FALSE(__asan_address_is_poisoned(block));
    EXPECT_TRUE(__asan_address_is_poisoned(block + 64));
    pool.deallocate_block(block);
    EXPECT_TRUE(__asan_address_is_poisoned(block));
    EXPECT_DEATH_IF_SUPPORTED(pool.deallocate_block(block), "");
}
#endif

} // namespace
} // namespace degitx
