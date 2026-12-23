#pragma once

// SpscQueue<T>: a bounded wait-free queue for exactly one producer thread and one consumer
// thread.
//
// Each side owns one position and keeps a cached copy of the other side's position, so in the
// steady state a push or pop touches only its own cache line and the element; the other line is
// re-read only when the queue looks full (producer) or empty (consumer). Cheaper than MpmcQueue
// whenever the one-producer/one-consumer shape is guaranteed, e.g. a thread handing work to
// its dedicated worker.
//
// Bounded, fixed capacity rounded up to a power of two, allocated once at construction, from Alloc
// (ResourceAllocator for a memory resource). No blocking. Elements may be any type with a nothrow
// destructor; they are constructed in place, destroyed on pop, and those still queued are destroyed
// with the queue. An exception from an element constructor or move leaves the queue unchanged.
//
// Thread-safety: try_push/try_emplace may be called by one producer thread at a time;
// try_pop/front/pop by one consumer thread at a time; size_approx/capacity by anyone. Handing a
// role to another thread needs external synchronization (e.g. joining the old thread).
// Construction and destruction must not race with any other call.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/cpu_relax.hpp>
#include <degitx/core/detail/uninitialized.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace degitx {

DEGITX_DISABLE_PADDING_WARNING_BEGIN

template <class T, class Alloc = std::allocator<T>>
class SpscQueue {
    static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
                  "SpscQueue elements must be non-const, non-volatile object types");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "SpscQueue elements must not throw on destruction");

public:
    using value_type = T;
    using size_type = std::size_t;
    using allocator_type = Alloc;

    // Allocates max(1, bit_ceil(capacity)) slots from `allocator`, and never again.
    explicit SpscQueue(size_type capacity, const Alloc& allocator = Alloc())
        : slots_(rounded_capacity(capacity), allocator), mask_(slots_.capacity() - 1) {}

    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;
    SpscQueue(SpscQueue&&) = delete;
    SpscQueue& operator=(SpscQueue&&) = delete;

    ~SpscQueue() {
        const size_type last = write_.load(std::memory_order_relaxed);
        for (size_type position = read_.load(std::memory_order_relaxed); position != last;
             ++position) {
            std::destroy_at(slot(position));
        }
    }

    // --- Producer -------------------------------------------------------------------------

    // Constructs an element from `args` at the tail. Returns false, without constructing
    // anything, when the queue is full.
    template <class... Args>
        requires std::constructible_from<T, Args...>
    [[nodiscard]] bool
    try_emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        const size_type position = write_.load(std::memory_order_relaxed);
        if (position - read_cache_ == capacity()) {
            read_cache_ = read_.load(std::memory_order_acquire);
            if (position - read_cache_ == capacity()) {
                return false;
            }
        }
        std::construct_at(slot(position), std::forward<Args>(args)...);
        write_.store(position + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_push(const T& value) { return try_emplace(value); }
    [[nodiscard]] bool try_push(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return try_emplace(std::move(value));
    }

    // --- Consumer -------------------------------------------------------------------------

    // The head element, or nullptr when the queue is empty. It stays valid until pop().
    [[nodiscard]] T* front() noexcept {
        const size_type position = read_.load(std::memory_order_relaxed);
        if (position == write_cache_) {
            write_cache_ = write_.load(std::memory_order_acquire);
            if (position == write_cache_) {
                return nullptr;
            }
        }
        return slot(position);
    }

    // Destroys the head element; front() must have returned non-null since the last pop().
    void pop() noexcept {
        const size_type position = read_.load(std::memory_order_relaxed);
        DEGITX_ASSERT(position != write_cache_);
        std::destroy_at(slot(position));
        read_.store(position + 1, std::memory_order_release);
    }

    // Moves the head element into `out`. Returns false when the queue is empty.
    [[nodiscard]] bool try_pop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>) {
        T* const element = front();
        if (element == nullptr) {
            return false;
        }
        out = std::move(*element);
        pop();
        return true;
    }

    // Removes and returns the head element, or std::nullopt when the queue is empty.
    [[nodiscard]] std::optional<T> try_pop() noexcept(std::is_nothrow_move_constructible_v<T>) {
        T* const element = front();
        if (element == nullptr) {
            return std::nullopt;
        }
        std::optional<T> result(std::move(*element));
        pop();
        return result;
    }

    // --- Any thread -----------------------------------------------------------------------

    // A snapshot that may be stale by the time it is used: for statistics and heuristics only.
    [[nodiscard]] size_type size_approx() const noexcept {
        const size_type read = read_.load(std::memory_order_acquire);
        const size_type write = write_.load(std::memory_order_acquire);
        return (std::min)(write - read, capacity());
    }

    [[nodiscard]] size_type capacity() const noexcept { return mask_ + 1; }

private:
    [[nodiscard]] static size_type rounded_capacity(size_type capacity) {
        constexpr size_type kMax = std::bit_floor(
            static_cast<size_type>((std::numeric_limits<std::ptrdiff_t>::max)()) / sizeof(T));
        DEGITX_CHECK_MSG(capacity <= kMax, "SpscQueue: capacity {} is too large", capacity);
        return std::bit_ceil(std::max<size_type>(capacity, 1));
    }

    [[nodiscard]] T* slot(size_type position) const noexcept {
        return slots_.data() + (position & mask_);
    }

    // Read-only after construction.
    detail::RawBuffer<T, Alloc> slots_;
    size_type mask_ = 0;

    // Producer's line: its position and its cached view of the consumer's.
    alignas(kDestructiveInterferenceSize) std::atomic<size_type> write_{0};
    size_type read_cache_ = 0;

    // Consumer's line.
    alignas(kDestructiveInterferenceSize) std::atomic<size_type> read_{0};
    size_type write_cache_ = 0;
};

DEGITX_DISABLE_PADDING_WARNING_END

} // namespace degitx
