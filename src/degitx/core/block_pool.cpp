#include <degitx/core/assert.hpp>
#include <degitx/core/block_pool.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/detail/poison.hpp>
#include <degitx/core/memory.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>

#if DEGITX_ASAN_ENABLED
#include <sanitizer/asan_interface.h>
#endif

namespace degitx {
namespace {

// Larger blocks, alignments and chunks are a mistake; the limit keeps the arithmetic from
// overflowing.
constexpr std::size_t kMaxSize = (std::numeric_limits<std::size_t>::max)() / 4;

} // namespace

BlockPool::BlockPool(const BlockPoolOptions& options, std::pmr::memory_resource* upstream)
    : block_alignment_((std::max)(options.block_alignment, alignof(Chunk))),
      blocks_per_chunk_(options.blocks_per_chunk),
      upstream_(upstream) {
    DEGITX_CHECK(upstream != nullptr);
    DEGITX_CHECK_MSG(std::has_single_bit(options.block_alignment) &&
                         options.block_alignment <= kMaxSize,
                     "BlockPool: alignment {} is not a power of two", options.block_alignment);
    DEGITX_CHECK_MSG(options.block_size > 0 && options.block_size <= kMaxSize,
                     "BlockPool: block size {}", options.block_size);
    DEGITX_CHECK_MSG(options.blocks_per_chunk > 0, "BlockPool: no blocks in a chunk");
    block_size_ = align_up((std::max)(options.block_size, sizeof(FreeBlock)), block_alignment_);
}

BlockPool::~BlockPool() {
    while (chunks_ != nullptr) {
        const Chunk chunk = *chunks_;
        detail::unpoison(chunk.memory, chunk.size);
        std::destroy_at(chunks_);
        upstream_->deallocate(chunk.memory, chunk.size, block_alignment_);
        chunks_ = chunk.next;
    }
}

void* BlockPool::allocate_block() {
    if (free_ != nullptr) {
        FreeBlock* const block = free_;
        detail::unpoison(block, block_size_);
        free_ = block->next;
        ++live_;
        return block;
    }
    if (fresh_ == fresh_end_) [[unlikely]] {
        add_chunk(blocks_per_chunk_);
    }
    std::byte* const block = fresh_;
    fresh_ += block_size_;
    ++live_;
    detail::unpoison(block, block_size_);
    return block;
}

void BlockPool::deallocate_block(void* block) noexcept {
    DEGITX_ASSERT(block != nullptr);
    DEGITX_ASSERT(live_ > 0);
#if DEGITX_ASAN_ENABLED
    DEGITX_CHECK_MSG(__asan_address_is_poisoned(block) == 0, "BlockPool: block returned twice");
#endif
    push_free(block);
    --live_;
}

void BlockPool::reserve(std::size_t blocks) {
    if (blocks > capacity_) {
        add_chunk((std::max)(blocks - capacity_, blocks_per_chunk_));
    }
}

void BlockPool::push_free(void* block) noexcept {
    free_ = std::construct_at(static_cast<FreeBlock*>(block), FreeBlock{.next = free_});
    detail::poison(block, block_size_);
}

void BlockPool::add_chunk(std::size_t blocks) {
    DEGITX_CHECK_MSG(blocks <= kMaxSize / block_size_, "BlockPool: {} blocks of {} bytes", blocks,
                     block_size_);
    const std::size_t blocks_size = blocks * block_size_;
    const std::size_t size = blocks_size + sizeof(Chunk);
    auto* const memory = static_cast<std::byte*>(upstream_->allocate(size, block_alignment_));
    // reserve() may leave fresh blocks in the previous chunk.
    for (; fresh_ != fresh_end_; fresh_ += block_size_) {
        detail::unpoison(fresh_, block_size_);
        push_free(fresh_);
    }
    chunks_ = std::construct_at(reinterpret_cast<Chunk*>(memory + blocks_size),
                                Chunk{.next = chunks_, .memory = memory, .size = size});
    fresh_ = memory;
    fresh_end_ = memory + blocks_size;
    detail::poison(memory, blocks_size);
    capacity_ += blocks;
    chunk_bytes_ += size;
}

void* BlockPool::do_allocate(std::size_t bytes, std::size_t alignment) {
    if (bytes <= block_size_ && alignment <= block_alignment_) {
        return allocate_block();
    }
    return upstream_->allocate(bytes, alignment);
}

void BlockPool::do_deallocate(void* memory, std::size_t bytes, std::size_t alignment) {
    if (bytes <= block_size_ && alignment <= block_alignment_) {
        deallocate_block(memory);
    } else {
        upstream_->deallocate(memory, bytes, alignment);
    }
}

bool BlockPool::do_is_equal(const std::pmr::memory_resource& other) const noexcept {
    return this == &other;
}

} // namespace degitx
