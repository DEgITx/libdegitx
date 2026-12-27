#pragma once

// BlockPool: hands out blocks of one size from larger chunks, in a few instructions each.
//
//     BlockPool pool({.block_size = sizeof(Node), .blocks_per_chunk = 256}, &arena);
//     pool.reserve(1000);                          // no allocation up to 1000 live blocks
//     std::pmr::list<Item> items(&pool);
//
// For objects of the same size that come and go in any order, where an arena cannot take them back
// and the heap would be a lock and a search each time: tree and list nodes, chunks of components.
// Unlike std::pmr::unsynchronized_pool_resource it has one block size, a reserve(), and the same
// behaviour with every standard library.
//
// Large blocks whose size is a power of two all start at the same place of the cache and push each
// other out of it. Ask for a cache line more: 16 KiB + 64 rather than 16 KiB.
//
// As a memory_resource it serves requests that fit a block and passes the others (a hash table's
// bucket array beside its nodes) on to upstream. Blocks never move. Chunks go back to upstream only
// when the pool is destroyed, together with the blocks nobody returned. In AddressSanitizer builds
// free blocks are poisoned and returning a block twice is a checked failure. Not thread-safe.

#include <degitx/core/export.hpp>

#include <cstddef>
#include <memory_resource>

namespace degitx {

struct BlockPoolOptions {
    std::size_t block_size = 0;
    // What operator new gives on 64-bit targets. Not alignof(std::max_align_t), which is 8 with
    // MSVC: requests for more than this bypass the blocks.
    std::size_t block_alignment = 16;
    std::size_t blocks_per_chunk = 64;
};

class BlockPool final : public std::pmr::memory_resource {
public:
    DEGITX_API explicit BlockPool(
        const BlockPoolOptions& options,
        std::pmr::memory_resource* upstream = std::pmr::get_default_resource());

    BlockPool(const BlockPool&) = delete;
    BlockPool& operator=(const BlockPool&) = delete;
    BlockPool(BlockPool&&) = delete;
    BlockPool& operator=(BlockPool&&) = delete;

    DEGITX_API ~BlockPool() override;

    [[nodiscard]] DEGITX_API void* allocate_block();

    // `block` comes from allocate_block() of this pool.
    DEGITX_API void deallocate_block(void* block) noexcept;

    // Makes room for `blocks` live blocks in all.
    DEGITX_API void reserve(std::size_t blocks);

    // At least what was asked for: rounded up to the alignment and to the size of a pointer.
    [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
    // Blocks handed out now.
    [[nodiscard]] std::size_t live_blocks() const noexcept { return live_; }
    // Blocks in all chunks.
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    // Bytes taken from upstream for the chunks.
    [[nodiscard]] std::size_t chunk_bytes() const noexcept { return chunk_bytes_; }

private:
    // At the end of each chunk, so that the first block gets the alignment of the chunk.
    struct Chunk {
        Chunk* next = nullptr;
        std::byte* memory = nullptr;
        std::size_t size = 0;
    };
    struct FreeBlock {
        FreeBlock* next = nullptr;
    };

    DEGITX_API void* do_allocate(std::size_t bytes, std::size_t alignment) override;
    DEGITX_API void do_deallocate(void* memory, std::size_t bytes, std::size_t alignment) override;
    [[nodiscard]] DEGITX_API bool
    do_is_equal(const std::pmr::memory_resource& other) const noexcept override;

    void add_chunk(std::size_t blocks);
    void push_free(void* block) noexcept;

    std::size_t block_alignment_;
    std::size_t block_size_ = 0;
    std::size_t blocks_per_chunk_;
    std::pmr::memory_resource* upstream_;
    FreeBlock* free_ = nullptr;
    // The part of the newest chunk that was never handed out. Not in the free list: linking the
    // blocks would touch the memory of all of them.
    std::byte* fresh_ = nullptr;
    std::byte* fresh_end_ = nullptr;
    Chunk* chunks_ = nullptr;
    std::size_t live_ = 0;
    std::size_t capacity_ = 0;
    std::size_t chunk_bytes_ = 0;
};

} // namespace degitx
