// Design: ARCHITECTURE §6.6.

#include <degitx/core/assert.hpp>
#include <degitx/net/receive_buffer.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace degitx::net {
namespace {

// One sample weighs 1/16 of the average: a single quiet moment does not shrink a busy buffer,
// and one big message is forgotten within a few dozen.
constexpr unsigned kUsageAverageShift = 4;

// Allocations are rounded to this, so 1.5x steps land on allocator-friendly sizes.
constexpr std::size_t kGranularity = 256;

constexpr std::size_t round_up(std::size_t n) noexcept {
    return (n + kGranularity - 1) / kGranularity * kGranularity;
}

} // namespace

ReceiveBuffer::ReceiveBuffer(std::size_t initial_capacity) {
    if (initial_capacity > 0) {
        grow_to(round_up(initial_capacity));
    }
}

ReceiveBuffer::ReceiveBuffer(ReceiveBuffer&& other) noexcept
    : storage_(std::move(other.storage_)),
      capacity_(std::exchange(other.capacity_, 0)),
      start_(std::exchange(other.start_, 0)),
      end_(std::exchange(other.end_, 0)),
      peak_(std::exchange(other.peak_, 0)),
      watermark_(std::exchange(other.watermark_, 0)),
      received_since_decay_(std::exchange(other.received_since_decay_, false)) {}

ReceiveBuffer& ReceiveBuffer::operator=(ReceiveBuffer&& other) noexcept {
    if (this != &other) {
        storage_ = std::move(other.storage_);
        capacity_ = std::exchange(other.capacity_, 0);
        start_ = std::exchange(other.start_, 0);
        end_ = std::exchange(other.end_, 0);
        peak_ = std::exchange(other.peak_, 0);
        watermark_ = std::exchange(other.watermark_, 0);
        received_since_decay_ = std::exchange(other.received_since_decay_, false);
    }
    return *this;
}

std::span<std::byte> ReceiveBuffer::prepare(std::size_t min_bytes) {
    if (capacity_ - end_ < min_bytes) {
        make_room(min_bytes);
    }
    // Demand, not only what arrives: a reader asks for a fixed chunk, and an allocation smaller
    // than that chunk is not idle memory however little the last message used.
    peak_ = std::max(peak_, size() + min_bytes);
    return {storage_.get() + end_, capacity_ - end_};
}

void ReceiveBuffer::commit(std::size_t bytes) {
    DEGITX_CHECK_MSG(bytes <= capacity_ - end_, "commit({}) past the prepared space ({})", bytes,
                     capacity_ - end_);
    end_ += bytes;
    peak_ = std::max(peak_, size());
    received_since_decay_ = true;
}

void ReceiveBuffer::drained() {
    // Rewinding keeps the steady state free of copies.
    start_ = 0;
    end_ = 0;
    sample_usage();
    maybe_shrink();
}

void ReceiveBuffer::compact() noexcept {
    if (start_ == 0) {
        return;
    }
    const std::size_t live = size();
    if (live > 0) {
        std::memmove(storage_.get(), storage_.get() + start_, live);
    }
    start_ = 0;
    end_ = live;
    sample_usage();
}

void ReceiveBuffer::decay() {
    if (capacity_ <= kMinCapacity) {
        return;
    }
    // Traffic since the last tick: consume() sampled it, and the size is in use.
    if (std::exchange(received_since_decay_, false)) {
        return;
    }
    // Data filling more than half the allocation: the free tail is worth less than copying the
    // data, and the next bytes would grow it back. Below that, a stalled partial message (a
    // length prefix that promised more) keeps its bytes but gives back the unused tail.
    if (size() * 2 > capacity_) {
        return;
    }
    // Halving (not one more zero sample) shrinks an idle buffer within a few ticks.
    watermark_ /= 2;
    maybe_shrink();
}

void ReceiveBuffer::clear() noexcept {
    start_ = 0;
    end_ = 0;
    peak_ = 0;
}

void ReceiveBuffer::reset() noexcept {
    storage_.reset();
    capacity_ = 0;
    start_ = 0;
    end_ = 0;
    peak_ = 0;
    watermark_ = 0;
    received_since_decay_ = false;
}

void ReceiveBuffer::make_room(std::size_t bytes) {
    const std::size_t live = size();
    DEGITX_CHECK_MSG(bytes <= std::numeric_limits<std::size_t>::max() / 2 - live,
                     "prepare({}) is too large", bytes);
    // Reclaiming the consumed front is enough: a copy of the data beats an allocation.
    if (capacity_ - live >= bytes) {
        compact();
        return;
    }
    grow_to(grown_capacity(live + bytes));
}

void ReceiveBuffer::grow_to(std::size_t capacity) {
    reallocate(capacity);
    // The buffer grew for a reason: restart the average at the new size, or it would be judged
    // oversized on the next drain and flap between two sizes.
    watermark_ = capacity_;
    peak_ = size();
}

std::size_t ReceiveBuffer::grown_capacity(std::size_t needed) const noexcept {
    std::size_t next = capacity_ + (capacity_ / 2);
    next = std::max({next, kMinCapacity, needed});
    return round_up(next);
}

void ReceiveBuffer::reallocate(std::size_t capacity) {
    const std::size_t live = size();
    DEGITX_ASSERT(capacity >= live);
    auto fresh = std::make_unique_for_overwrite<std::byte[]>(capacity);
    if (live > 0) {
        std::memcpy(fresh.get(), storage_.get() + start_, live);
    }
    storage_ = std::move(fresh);
    capacity_ = capacity;
    start_ = 0;
    end_ = live;
}

void ReceiveBuffer::sample_usage() noexcept {
    // Rounded up, so the average reaches a steady peak instead of stalling below it.
    constexpr std::size_t kWeight = std::size_t{1} << kUsageAverageShift;
    watermark_ = ((watermark_ * (kWeight - 1)) + peak_ + (kWeight - 1)) / kWeight;
    peak_ = size();
}

void ReceiveBuffer::maybe_shrink() {
    // Only when the allocation is clearly oversized for recent demand: a buffer between two
    // messages must not free and reallocate itself on every message.
    if (capacity_ <= kMinCapacity || capacity_ / 2 <= watermark_) {
        return;
    }
    // Straight to recent demand (at least halving), never below the data held.
    const std::size_t target = round_up(std::max({kMinCapacity, size(), watermark_}));
    if (target < capacity_) {
        reallocate(target);
    }
}

} // namespace degitx::net
