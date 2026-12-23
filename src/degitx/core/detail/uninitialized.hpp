#pragma once

// Raw storage helpers for the containers of degitx::core.

#include <degitx/core/compiler.hpp>

#include <cstddef>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>

namespace degitx::detail {

// Moves [first, last) into uninitialized memory at `dest` if T's move constructor cannot throw
// (or T is move-only), copies otherwise: the source stays intact if an element throws, which
// gives container growth the strong exception guarantee (std::move_if_noexcept for ranges).
// On an exception the elements already constructed at `dest` are destroyed. Returns the end of
// the constructed range.
template <class T>
T* uninitialized_move_if_noexcept(T* first, T* last, T* dest) {
    if constexpr (std::is_nothrow_move_constructible_v<T> || !std::is_copy_constructible_v<T>) {
        return std::uninitialized_move(first, last, dest);
    } else {
        return std::uninitialized_copy(first, last, dest);
    }
}

// Moves [first, last) into uninitialized memory at `dest` and ends the life of the originals, in
// one pass: moving everything and destroying it afterwards goes over the source twice. The ranges
// do not overlap. For types whose move constructor cannot throw.
template <class T>
    requires std::is_nothrow_move_constructible_v<T>
void relocate(T* first, T* last, T* dest) noexcept {
    if constexpr (std::is_trivially_copyable_v<T>) {
        if (first != last) { // an empty range may be null, which memcpy must not get
            std::memcpy(static_cast<void*>(dest), static_cast<const void*>(first),
                        static_cast<std::size_t>(last - first) * sizeof(T));
        }
    } else {
        for (; first != last; ++first, ++dest) {
            std::construct_at(dest, std::move(*first));
            std::destroy_at(first);
        }
    }
}

// An owned block of uninitialized storage for `capacity` objects of type T (from std::allocator<T>
// by default, so over-aligned types are fine). It never constructs or destroys elements: the owner
// tracks which slots are alive. The allocator moves with the block.
template <class T, class Alloc = std::allocator<T>>
class RawBuffer {
    using AllocTraits = std::allocator_traits<Alloc>;

    static_assert(std::is_same_v<typename AllocTraits::value_type, T> &&
                      std::is_same_v<typename AllocTraits::pointer, T*>,
                  "the allocator must hand out T*");

public:
    RawBuffer() noexcept(std::is_nothrow_default_constructible_v<Alloc>) = default;
    explicit RawBuffer(std::size_t capacity, const Alloc& allocator = Alloc())
        : alloc_(allocator),
          data_(capacity == 0 ? nullptr : AllocTraits::allocate(alloc_, capacity)),
          capacity_(capacity) {}

    RawBuffer(RawBuffer&& other) noexcept
        : alloc_(other.alloc_),
          data_(std::exchange(other.data_, nullptr)),
          capacity_(std::exchange(other.capacity_, 0)) {}
    RawBuffer& operator=(RawBuffer&& other) noexcept {
        RawBuffer(std::move(other)).swap(*this);
        return *this;
    }
    RawBuffer(const RawBuffer&) = delete;
    RawBuffer& operator=(const RawBuffer&) = delete;

    ~RawBuffer() {
        if (data_ != nullptr) {
            AllocTraits::deallocate(alloc_, data_, capacity_);
        }
    }

    void swap(RawBuffer& other) noexcept {
        std::swap(alloc_, other.alloc_);
        std::swap(data_, other.data_);
        std::swap(capacity_, other.capacity_);
    }

    // Hands the block over to the caller, who must return it to the same allocator with the same
    // capacity.
    [[nodiscard]] T* release() noexcept {
        capacity_ = 0;
        return std::exchange(data_, nullptr);
    }

    [[nodiscard]] T* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] const Alloc& allocator() const noexcept { return alloc_; }

private:
    DEGITX_NO_UNIQUE_ADDRESS Alloc alloc_{};
    T* data_ = nullptr;
    std::size_t capacity_ = 0;
};

} // namespace degitx::detail
