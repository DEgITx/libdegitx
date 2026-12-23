#include <degitx/core/arena.hpp>
#include <degitx/core/assert.hpp>
#include <degitx/core/detail/poison.hpp>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>

namespace degitx {
namespace {

// Upstream blocks are aligned like operator new; the header is padded to keep the data area
// aligned the same way.
constexpr std::size_t kBlockAlignment = alignof(std::max_align_t);

// Largest size or alignment accepted, so that the block size arithmetic cannot overflow.
constexpr std::size_t kMaxRequest = std::numeric_limits<std::size_t>::max() / 4;

void poison(const std::byte* begin, const std::byte* end) noexcept {
    detail::poison(begin, static_cast<std::size_t>(end - begin));
}

using detail::unpoison;

} // namespace

MonotonicArena::MonotonicArena(std::size_t block_size, std::pmr::memory_resource* upstream)
    : first_block_size_(std::clamp<std::size_t>(block_size, 64, kMaxRequest)),
      next_block_size_(first_block_size_),
      upstream_(upstream) {
    DEGITX_CHECK(upstream != nullptr);
}

MonotonicArena::MonotonicArena(std::span<std::byte> buffer, std::pmr::memory_resource* upstream)
    : first_block_size_(std::clamp<std::size_t>(buffer.size(), kDefaultBlockSize, kMaxBlockSize)),
      next_block_size_(first_block_size_),
      upstream_(upstream) {
    DEGITX_CHECK(upstream != nullptr);
    if (!buffer.empty()) {
        initial_.begin = buffer.data();
        initial_.end = buffer.data() + buffer.size();
        first_ = &initial_;
        enter(&initial_);
        poison(initial_.begin, initial_.end);
    }
}

MonotonicArena::~MonotonicArena() {
    release();
    // The caller gets its buffer back fully addressable.
    if (initial_.begin != nullptr) {
        unpoison(initial_.begin, static_cast<std::size_t>(initial_.end - initial_.begin));
    }
}

void MonotonicArena::enter(Block* block) noexcept {
    current_ = block;
    cursor_ = block->begin;
}

void MonotonicArena::rewind(const Marker& marker) noexcept {
    DEGITX_ASSERT(marker.used_ <= used_);
    Block* const target = marker.block_ != nullptr ? marker.block_ : first_;
    if (target == nullptr) {
        return; // nothing was ever allocated
    }
    std::byte* const target_cursor = marker.block_ != nullptr ? marker.cursor_ : target->begin;

    // Poison what is being freed: the rest of the target block and every block up to the
    // current one (spare blocks after it are poisoned already).
    if (target == current_) {
        poison(target_cursor, cursor_);
    } else {
        poison(target_cursor, target->end);
        for (Block* block = target->next; block != nullptr; block = block->next) {
            poison(block->begin, block == current_ ? cursor_ : block->end);
            if (block == current_) {
                break;
            }
        }
    }
    current_ = target;
    cursor_ = target_cursor;
    used_ = marker.used_;
}

void MonotonicArena::release() noexcept {
    for (Block* block = first_; block != nullptr;) {
        Block* const next = block->next;
        if (block != &initial_) {
            unpoison(block->begin, static_cast<std::size_t>(block->end - block->begin));
            const std::size_t size = block->allocation_size;
            std::destroy_at(block);
            upstream_->deallocate(block, size, kBlockAlignment);
        }
        block = next;
    }
    initial_.next = nullptr;
    current_ = nullptr;
    cursor_ = nullptr;
    used_ = 0;
    next_block_size_ = first_block_size_;
    first_ = nullptr;
    if (initial_.begin != nullptr) {
        first_ = &initial_;
        enter(&initial_);
        poison(initial_.begin, initial_.end);
    }
}

std::size_t MonotonicArena::capacity() const noexcept {
    std::size_t total = 0;
    for (const Block* block = first_; block != nullptr; block = block->next) {
        total += static_cast<std::size_t>(block->end - block->begin);
    }
    return total;
}

void* MonotonicArena::do_allocate(std::size_t bytes, std::size_t alignment) {
    DEGITX_ASSERT(std::has_single_bit(alignment));
    bytes = std::max<std::size_t>(bytes, 1); // distinct non-null pointers for empty requests
    if (void* result = try_bump(bytes, alignment)) [[likely]] {
        return result;
    }
    return allocate_slow(bytes, alignment);
}

void MonotonicArena::do_deallocate(void* /*pointer*/, std::size_t /*bytes*/,
                                   std::size_t /*alignment*/) {
    // Monotonic: memory is reclaimed by rewind/reset/release.
}

bool MonotonicArena::do_is_equal(const std::pmr::memory_resource& other) const noexcept {
    return this == &other;
}

void* MonotonicArena::try_bump(std::size_t bytes, std::size_t alignment) noexcept {
    if (current_ == nullptr) {
        return nullptr;
    }
    // Align the address, not the offset: the caller's buffer may start anywhere.
    const auto address = reinterpret_cast<std::uintptr_t>(cursor_);
    const std::size_t padding = (alignment - (address & (alignment - 1))) & (alignment - 1);
    const auto available = static_cast<std::size_t>(current_->end - cursor_);
    if (padding > available || bytes > available - padding) {
        return nullptr;
    }
    std::byte* const result = cursor_ + padding;
    cursor_ = result + bytes;
    used_ += padding + bytes;
    unpoison(result, bytes);
    return result;
}

void* MonotonicArena::allocate_slow(std::size_t bytes, std::size_t alignment) {
    DEGITX_CHECK_MSG(bytes <= kMaxRequest && alignment <= kMaxRequest,
                     "MonotonicArena: request of {} bytes aligned to {} is too large", bytes,
                     alignment);
    // Reuse the next spare block (left by a rewind) if the request fits there.
    if (current_ != nullptr && current_->next != nullptr) {
        Block* const spare = current_->next;
        Block* const previous = current_;
        std::byte* const previous_cursor = cursor_;
        enter(spare);
        if (void* result = try_bump(bytes, alignment)) {
            // The unused tail of the previous block counts as used: markers stay monotonic.
            used_ += static_cast<std::size_t>(previous->end - previous_cursor);
            return result;
        }
        current_ = previous;
        cursor_ = previous_cursor;
    }

    Block* const block = allocate_block(bytes, alignment);
    // Insert after the current block, ahead of any spare blocks.
    if (current_ != nullptr) {
        used_ += static_cast<std::size_t>(current_->end - cursor_);
        block->next = current_->next;
        current_->next = block;
    } else {
        first_ = block;
    }
    enter(block);
    void* result = try_bump(bytes, alignment);
    DEGITX_ASSERT(result != nullptr);
    return result;
}

MonotonicArena::Block* MonotonicArena::allocate_block(std::size_t bytes, std::size_t alignment) {
    constexpr std::size_t kHeaderSize =
        (sizeof(Block) + kBlockAlignment - 1) & ~(kBlockAlignment - 1);
    // The data area is aligned to kBlockAlignment; stricter alignment may need padding.
    const std::size_t worst_case =
        bytes + (alignment > kBlockAlignment ? alignment - kBlockAlignment : 0);
    const std::size_t data_size = std::max(worst_case, next_block_size_);
    const std::size_t allocation_size = kHeaderSize + data_size;

    auto* const memory =
        static_cast<std::byte*>(upstream_->allocate(allocation_size, kBlockAlignment));
    Block* const block = std::construct_at(reinterpret_cast<Block*>(memory));
    block->begin = memory + kHeaderSize;
    block->end = memory + allocation_size;
    block->allocation_size = allocation_size;
    poison(block->begin, block->end);

    if (next_block_size_ < kMaxBlockSize) {
        next_block_size_ = std::min(next_block_size_ * 2, kMaxBlockSize);
    }
    return block;
}

} // namespace degitx
