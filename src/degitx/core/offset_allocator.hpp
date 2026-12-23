#pragma once

// OffsetAllocator: hands out ranges [offset, offset + size) of something it never touches: indices
// in a buffer on the GPU, pages of an atlas, slots of a particle array, sectors of a file.
//
//     OffsetAllocator indices(kIndexCapacity);
//     if (const std::optional<std::uint64_t> first = indices.allocate(mesh.index_count)) { ... }
//     indices.deallocate(*first, mesh.index_count);
//
// Takes the first free range that is large enough, not the best one: neighbours merge when ranges
// come back, so the list of free ranges stays short, and looking through all of it for a tighter
// fit costs more than the occasional larger hole. allocate() is O(free ranges), deallocate()
// O(log n) plus moving the entries behind it.
//
// Memory is needed only for the list of free ranges, which is never longer than the number of live
// ranges plus one: reserve(n) makes everything up to n - 1 live ranges free of allocations. Copying
// follows the allocator, as in IntervalSet. Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/interval_set.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace degitx {

template <class Alloc = std::allocator<Interval<std::uint64_t>>>
class BasicOffsetAllocator {
public:
    explicit BasicOffsetAllocator(const Alloc& allocator = Alloc()) : free_(allocator) {}
    explicit BasicOffsetAllocator(std::uint64_t capacity, const Alloc& allocator = Alloc())
        : free_(allocator) {
        reset(capacity);
    }

    // Starts over: all of [0, capacity) is free. Keeps the memory of the list.
    void reset(std::uint64_t capacity) {
        free_.clear();
        free_.insert(0, capacity);
        capacity_ = capacity;
    }

    // Memory for a list of `ranges` free ranges.
    void reserve(std::size_t ranges) { free_.reserve(ranges); }

    // The offset of a range of `size`, or nullopt if no free range is that long. An empty range has
    // no place of its own: nullopt as well.
    [[nodiscard]] std::optional<std::uint64_t> allocate(std::uint64_t size) {
        if (size == 0) {
            return std::nullopt;
        }
        const auto range =
            std::ranges::find_if(free_, [size](const Interval<std::uint64_t>& candidate) {
                return candidate.length() >= size;
            });
        if (range == free_.end()) {
            return std::nullopt;
        }
        const std::uint64_t offset = range->begin;
        free_.erase_front(range, size);
        return offset;
    }

    // Returns a range from allocate(). A range that is free already or lies
    // outside is a checked failure: the next owner would share it.
    void deallocate(std::uint64_t offset, std::uint64_t size) {
        DEGITX_CHECK_MSG(size <= capacity_ && offset <= capacity_ - size,
                         "OffsetAllocator: [{}, +{}) is outside of {}", offset, size, capacity_);
        const std::uint64_t added = free_.insert(offset, offset + size);
        DEGITX_CHECK_MSG(added == size, "OffsetAllocator: [{}, +{}) was partly free", offset, size);
    }

    [[nodiscard]] std::uint64_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint64_t used() const noexcept { return capacity_ - free_.covered(); }

    // The longest range allocate() can give now: less than capacity() - used() by what
    // fragmentation costs.
    [[nodiscard]] std::uint64_t largest_free() const noexcept {
        std::uint64_t largest = 0;
        for (const Interval<std::uint64_t>& range : free_) {
            largest = (std::max)(largest, range.length());
        }
        return largest;
    }

    // The free ranges, lowest first.
    [[nodiscard]] const IntervalSet<std::uint64_t, Alloc>& free_ranges() const noexcept {
        return free_;
    }

private:
    IntervalSet<std::uint64_t, Alloc> free_;
    std::uint64_t capacity_ = 0;
};

using OffsetAllocator = BasicOffsetAllocator<>;

} // namespace degitx
