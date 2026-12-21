// Design: ARCHITECTURE §6.6. Chunk blocks are not zero-filled: an in-place append writes
// every byte it claims.

#include <degitx/core/assert.hpp>
#include <degitx/net/send_buffer.hpp>

#include <algorithm>
#include <cstring>
#include <type_traits>
#include <utility>

namespace degitx::net {
namespace {

// Slots of the chunk vector kept across a full drain; a larger vector, grown by a backlog, is
// given back.
constexpr std::size_t kMaxRetainedSlots = 64;

} // namespace

// gather() views point into chunk storage while the vector of chunks may grow: growth must move
// chunks (never copy them), or the storage would be reallocated under the views.
static_assert(std::is_nothrow_move_constructible_v<
              std::variant<std::unique_ptr<std::byte[]>, std::string, std::vector<std::byte>,
                           std::vector<std::uint8_t>>>);

SendBuffer::SendBuffer(SendBuffer&& other) noexcept
    : chunks_(std::move(other.chunks_)),
      head_(std::exchange(other.head_, 0)),
      pending_(std::exchange(other.pending_, 0)),
      allocated_(std::exchange(other.allocated_, 0)),
      spare_(std::move(other.spare_)),
      spare_capacity_(std::exchange(other.spare_capacity_, 0)),
      queued_since_decay_(std::exchange(other.queued_since_decay_, false)) {
    other.clear();
}

SendBuffer& SendBuffer::operator=(SendBuffer&& other) noexcept {
    if (this != &other) {
        chunks_ = std::move(other.chunks_);
        head_ = std::exchange(other.head_, 0);
        pending_ = std::exchange(other.pending_, 0);
        allocated_ = std::exchange(other.allocated_, 0);
        spare_ = std::move(other.spare_);
        spare_capacity_ = std::exchange(other.spare_capacity_, 0);
        queued_since_decay_ = std::exchange(other.queued_since_decay_, false);
        other.clear();
    }
    return *this;
}

void SendBuffer::append(std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return;
    }
    const std::span<std::byte> slot = append_slot(bytes.size());
    std::memcpy(slot.data(), bytes.data(), bytes.size());
}

void SendBuffer::append(std::string&& text) {
    if (text.size() < kMinAdoptedSize) {
        append(std::string_view(text));
        return;
    }
    // Large enough to live on the heap, so moving the string keeps its bytes in place.
    adopt(std::move(text));
}

void SendBuffer::append(std::vector<std::byte>&& bytes) {
    if (bytes.size() < kMinAdoptedSize) {
        append(std::span<const std::byte>(bytes));
        return;
    }
    adopt(std::move(bytes));
}

void SendBuffer::append(std::vector<std::uint8_t>&& bytes) {
    if (bytes.size() < kMinAdoptedSize) {
        append(std::as_bytes(std::span(bytes)));
        return;
    }
    adopt(std::move(bytes));
}

template <class Bytes>
void SendBuffer::adopt(Bytes&& bytes) {
    static_assert(!std::is_lvalue_reference_v<Bytes>);
    Chunk chunk;
    chunk.size = bytes.size();
    // The whole allocation: what allocated() counts here is what it drops when the chunk is sent.
    chunk.capacity = bytes.capacity();
    chunk.owner = std::forward<Bytes>(bytes);
    chunk.data = std::as_writable_bytes(std::span(std::get<Bytes>(chunk.owner))).data();
    pending_ += chunk.size;
    allocated_ += chunk.capacity;
    queued_since_decay_ = true;
    chunks_.push_back(std::move(chunk));
}

std::span<std::byte> SendBuffer::append_slot(std::size_t size) {
    if (size == 0) {
        return {};
    }
    Chunk* chunk = packable_tail(size);
    if (chunk == nullptr) {
        chunk = &new_block(size);
    }
    std::byte* const at = chunk->data + chunk->size;
    chunk->size += size;
    pending_ += size;
    queued_since_decay_ = true;
    return {at, size};
}

SendBuffer::Chunk* SendBuffer::packable_tail(std::size_t bytes) noexcept {
    if (head_ == chunks_.size()) {
        return nullptr;
    }
    Chunk& tail = chunks_.back();
    if (!std::holds_alternative<Block>(tail.owner) || tail.capacity - tail.size < bytes) {
        return nullptr;
    }
    return &tail;
}

SendBuffer::Chunk& SendBuffer::new_block(std::size_t bytes) {
    Block block;
    std::size_t capacity = 0;
    if (spare_capacity_ >= bytes) {
        block = std::move(spare_);
        capacity = std::exchange(spare_capacity_, 0);
    } else {
        // A small message opens a block with room for those behind it (more when the last block
        // was filled by such messages); a large one is sized exactly.
        const bool packing =
            head_ != chunks_.size() && std::holds_alternative<Block>(chunks_.back().owner);
        capacity = std::max(bytes, packing ? kChunkCapacity : kMinChunkCapacity);
        block = std::make_unique_for_overwrite<std::byte[]>(capacity);
    }
    // Filled in place: this runs for every message of a connection that keeps up.
    Chunk& chunk = chunks_.emplace_back();
    chunk.data = block.get();
    chunk.capacity = capacity;
    std::get<Block>(chunk.owner) = std::move(block);
    allocated_ += capacity;
    return chunk;
}

std::size_t SendBuffer::gather(std::span<ConstBuffer> out, std::size_t max_bytes) const noexcept {
    std::size_t count = 0;
    std::size_t bytes = 0;
    for (std::size_t i = head_; i < chunks_.size() && count < out.size(); ++i) {
        const Chunk& chunk = chunks_[i];
        const std::size_t remaining = chunk.size - chunk.sent;
        out[count++] = ConstBuffer(chunk.data + chunk.sent, remaining);
        // Checked after taking the buffer, so the first one is described even if it alone
        // exceeds the limit.
        bytes += remaining;
        if (bytes >= max_bytes) {
            break;
        }
    }
    return count;
}

ConstBuffer SendBuffer::front() const noexcept {
    if (head_ == chunks_.size()) {
        return {};
    }
    const Chunk& chunk = chunks_[head_];
    return {chunk.data + chunk.sent, chunk.size - chunk.sent};
}

void SendBuffer::pop_front(std::size_t bytes) {
    DEGITX_CHECK_MSG(bytes <= pending_, "pop_front({}) past the queued bytes ({})", bytes,
                     pending_);
    while (bytes > 0) {
        Chunk& chunk = chunks_[head_];
        const std::size_t remaining = chunk.size - chunk.sent;
        if (bytes < remaining) {
            chunk.sent += bytes;
            pending_ -= bytes;
            break;
        }
        bytes -= remaining;
        pending_ -= remaining;
        release_front_chunk();
    }
    reclaim_slots();
}

void SendBuffer::release_front_chunk() noexcept {
    Chunk& chunk = chunks_[head_];
    ++head_;
    allocated_ -= chunk.capacity;
    if (auto* block = std::get_if<Block>(&chunk.owner)) {
        // Keep one small block for the next message; payload-sized blocks are freed.
        if (chunk.capacity <= kChunkCapacity && chunk.capacity > spare_capacity_) {
            spare_ = std::move(*block);
            spare_capacity_ = chunk.capacity;
        }
        // Free now rather than when the slot is reclaimed: allocated() must not count it, and the
        // memory must not outlive that count.
        block->reset();
    } else {
        chunk.owner = Block();
    }
    chunk.data = nullptr;
}

void SendBuffer::reclaim_slots() {
    if (head_ == 0) {
        return;
    }
    if (head_ == chunks_.size()) {
        // Drained, the common case: keep the vector's storage for the next burst.
        chunks_.clear();
        head_ = 0;
        if (chunks_.capacity() > kMaxRetainedSlots) {
            std::vector<Chunk>().swap(chunks_);
            chunks_.reserve(kMaxRetainedSlots);
        }
        return;
    }
    // A backlog that never drains: drop the dead front once it is half the vector, so each move
    // is paid for by a retired slot (amortized O(1)).
    if (head_ * 2 >= chunks_.size()) {
        chunks_.erase(chunks_.begin(),
                      chunks_.begin() + static_cast<std::vector<Chunk>::difference_type>(head_));
        head_ = 0;
    }
}

void SendBuffer::decay() noexcept {
    if (std::exchange(queued_since_decay_, false) || !empty()) {
        return;
    }
    clear();
}

void SendBuffer::clear() noexcept {
    std::vector<Chunk>().swap(chunks_);
    head_ = 0;
    pending_ = 0;
    allocated_ = 0;
    spare_.reset();
    spare_capacity_ = 0;
    queued_since_decay_ = false;
}

} // namespace degitx::net
