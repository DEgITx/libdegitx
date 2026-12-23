#pragma once

// MpmcQueue<T>: a bounded lock-free queue for any number of producer and consumer threads
// (Dmitry Vyukov's bounded MPMC algorithm).
//
// Every cell carries a sequence number that tells producers and consumers whether it is free
// or filled for the current lap, so an operation is one CAS on the shared position plus one
// release store on the cell. A thread pre-empted inside an operation blocks only the cell it
// claimed; other threads keep using the others (a later consumer may see that cell as "empty"
// until it is published, which keeps FIFO order per producer).
//
// Bounded by design: try_push() reports a full queue at the point where the caller still knows
// who is too slow and can decide (drop, retry, spill elsewhere). The capacity is fixed at
// construction and rounded up to a power of two (minimum 2); memory is allocated once, from Alloc
// (ResourceAllocator for a memory resource).
// There is no blocking: the async runtime's Channel builds waiting on top of non-blocking queues.
//
// Elements may be any type with a nothrow move constructor and destructor; they are constructed
// in place and destroyed on pop, and those still queued are destroyed with the queue. If
// constructing an element may throw, try_emplace() builds it before claiming a cell, so a
// throwing constructor never leaves a claimed but unpublished cell behind.
//
// Thread-safety: try_push/try_emplace/try_pop may be called concurrently from any threads.
// Construction and destruction must not race with any other call (the owner ensures all users
// are gone, e.g. joined, before destroying the queue).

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

// The positions sit on their own cache lines on purpose (no false sharing between producers and
// consumers); the padding analysis would have them packed.
template <class T, class Alloc = std::allocator<T>>
class MpmcQueue { // NOLINT(clang-analyzer-optin.performance.Padding)
    static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
                  "MpmcQueue elements must be non-const, non-volatile object types");
    static_assert(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_destructible_v<T>,
                  "MpmcQueue elements must be nothrow move-constructible and destructible");

public:
    using value_type = T;
    using size_type = std::size_t;
    using allocator_type = Alloc;

    // Allocates max(2, bit_ceil(capacity)) cells from `allocator`, and never again.
    explicit MpmcQueue(size_type capacity, const Alloc& allocator = Alloc())
        : cells_(rounded_capacity(capacity), CellAlloc(allocator)), mask_(cells_.capacity() - 1) {
        for (size_type i = 0; i < cells_.capacity(); ++i) {
            // A cell whose sequence equals its index waits for the producer of that position.
            std::construct_at(cells_.data() + i)->sequence.store(i, std::memory_order_relaxed);
        }
    }

    MpmcQueue(const MpmcQueue&) = delete;
    MpmcQueue& operator=(const MpmcQueue&) = delete;
    MpmcQueue(MpmcQueue&&) = delete;
    MpmcQueue& operator=(MpmcQueue&&) = delete;

    ~MpmcQueue() {
        // No concurrent users remain, so [dequeue, enqueue) are exactly the filled cells.
        const size_type last = enqueue_position_.load(std::memory_order_relaxed);
        for (size_type position = dequeue_position_.load(std::memory_order_relaxed);
             position != last; ++position) {
            std::destroy_at(cell(position).element());
        }
        std::destroy(cells_.data(), cells_.data() + cells_.capacity());
    }

    // Constructs an element from `args` at the tail. Returns false, without constructing
    // anything, when the queue is full.
    template <class... Args>
        requires std::constructible_from<T, Args...>
    [[nodiscard]] bool
    try_emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        if constexpr (!std::is_nothrow_constructible_v<T, Args...>) {
            // Build outside the queue: a throw after claiming a cell would wedge it forever.
            T value(std::forward<Args>(args)...);
            return try_emplace(std::move(value));
        } else {
            const Claim claim = claim_for_push();
            if (claim.cell == nullptr) {
                return false;
            }
            std::construct_at(claim.cell->element(), std::forward<Args>(args)...);
            // Publish: a consumer that sees this sequence also sees the element.
            claim.cell->sequence.store(claim.position + 1, std::memory_order_release);
            return true;
        }
    }

    [[nodiscard]] bool try_push(const T& value) { return try_emplace(value); }
    [[nodiscard]] bool try_push(T&& value) noexcept { return try_emplace(std::move(value)); }

    // Moves the head element into `out`. Returns false when the queue is empty.
    [[nodiscard]] bool try_pop(T& out) noexcept
        requires std::is_nothrow_move_assignable_v<T>
    {
        return consume([&out](T& element) noexcept { out = std::move(element); });
    }

    // Removes and returns the head element, or std::nullopt when the queue is empty.
    [[nodiscard]] std::optional<T> try_pop() noexcept {
        std::optional<T> result;
        consume([&result](T& element) noexcept { result.emplace(std::move(element)); });
        return result;
    }

    // A snapshot that may be stale by the time it is used: for statistics and heuristics only.
    [[nodiscard]] size_type size_approx() const noexcept {
        const size_type dequeue = dequeue_position_.load(std::memory_order_relaxed);
        const size_type enqueue = enqueue_position_.load(std::memory_order_relaxed);
        // The two loads are not atomic together; clamp the transient inversions.
        const auto difference = static_cast<std::ptrdiff_t>(enqueue - dequeue);
        if (difference <= 0) {
            return 0;
        }
        return (std::min)(static_cast<size_type>(difference), capacity());
    }

    [[nodiscard]] size_type capacity() const noexcept { return mask_ + 1; }

private:
    struct Cell {
        std::atomic<size_type> sequence{0};
        alignas(T) std::byte storage[sizeof(T)];

        [[nodiscard]] T* element() noexcept { return reinterpret_cast<T*>(&storage); }
    };

    using CellAlloc = typename std::allocator_traits<Alloc>::template rebind_alloc<Cell>;

    [[nodiscard]] static size_type rounded_capacity(size_type capacity) {
        constexpr size_type kMax = std::bit_floor(
            static_cast<size_type>((std::numeric_limits<std::ptrdiff_t>::max)()) / sizeof(Cell));
        DEGITX_CHECK_MSG(capacity <= kMax, "MpmcQueue: capacity {} is too large", capacity);
        return std::bit_ceil(std::max<size_type>(capacity, 2));
    }

    [[nodiscard]] Cell& cell(size_type position) const noexcept {
        return cells_.data()[position & mask_];
    }

    struct Claim {
        Cell* cell = nullptr; // null when the queue is full
        size_type position = 0;
    };

    // Claims the cell for the next enqueue position.
    [[nodiscard]] Claim claim_for_push() noexcept {
        size_type position = enqueue_position_.load(std::memory_order_relaxed);
        while (true) {
            Cell& candidate = cell(position);
            const size_type sequence = candidate.sequence.load(std::memory_order_acquire);
            const auto lag = static_cast<std::ptrdiff_t>(sequence - position);
            if (lag == 0) {
                if (enqueue_position_.compare_exchange_weak(position, position + 1,
                                                            std::memory_order_relaxed)) {
                    return {&candidate, position};
                }
                // `position` was reloaded by the failed CAS.
            } else if (lag < 0) {
                return {}; // the cell still holds the element from the previous lap
            } else {
                position = enqueue_position_.load(std::memory_order_relaxed);
            }
        }
    }

    // Hands the head element to `take` and frees its cell. Returns false when empty.
    template <class Take>
    bool consume(Take take) noexcept {
        size_type position = dequeue_position_.load(std::memory_order_relaxed);
        while (true) {
            Cell& candidate = cell(position);
            const size_type sequence = candidate.sequence.load(std::memory_order_acquire);
            const auto lag = static_cast<std::ptrdiff_t>(sequence - (position + 1));
            if (lag == 0) {
                if (dequeue_position_.compare_exchange_weak(position, position + 1,
                                                            std::memory_order_relaxed)) {
                    T* const element = candidate.element();
                    take(*element);
                    std::destroy_at(element);
                    // Free for the producer of the same index on the next lap.
                    candidate.sequence.store(position + capacity(), std::memory_order_release);
                    return true;
                }
            } else if (lag < 0) {
                return false; // not yet published: empty
            } else {
                position = dequeue_position_.load(std::memory_order_relaxed);
            }
        }
    }

    // Read-only after construction; kept apart from the contended positions below.
    detail::RawBuffer<Cell, CellAlloc> cells_;
    size_type mask_ = 0;

    alignas(kDestructiveInterferenceSize) std::atomic<size_type> enqueue_position_{0};
    alignas(kDestructiveInterferenceSize) std::atomic<size_type> dequeue_position_{0};
};

DEGITX_DISABLE_PADDING_WARNING_END

} // namespace degitx
