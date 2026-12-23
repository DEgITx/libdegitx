#pragma once

// ResourceAllocator<T>: takes the memory of a container from a std::pmr::memory_resource chosen at
// run time: an arena, a pool, a resource that counts what one subsystem uses (ADR 0025).
//
//     MonotonicArena arena;
//     Array<int, 0, ResourceAllocator<int>> values(&arena);
//
// It differs from std::pmr::polymorphic_allocator in one thing: the resource travels with the
// memory when a container is moved or swapped. A move is therefore always a pointer swap and never
// allocates, while a pmr container moved between two resources copies its elements one by one. The
// price: after `a = std::move(b)`, a allocates from b's resource, which must outlive a.
//
// Elements are not given the resource (no uses-allocator construction): a container of containers
// passes it to them explicitly. A default-constructed ResourceAllocator uses
// std::pmr::get_default_resource(). As thread-safe as the resource it points to.

#include <degitx/core/assert.hpp>

#include <cstddef>
#include <limits>
#include <memory_resource>
#include <type_traits>

namespace degitx {

template <class T>
class ResourceAllocator {
public:
    using value_type = T;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::false_type;

    ResourceAllocator() noexcept : resource_(std::pmr::get_default_resource()) {}

    // Implicit, like std::pmr::polymorphic_allocator: containers take `&arena`.
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
    ResourceAllocator(std::pmr::memory_resource* resource) noexcept : resource_(resource) {
        DEGITX_ASSERT(resource != nullptr);
    }

    template <class U>
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
    ResourceAllocator(const ResourceAllocator<U>& other) noexcept : resource_(other.resource()) {}

    [[nodiscard]] T* allocate(std::size_t count) {
        DEGITX_CHECK_MSG(count <= (std::numeric_limits<std::size_t>::max)() / sizeof(T),
                         "ResourceAllocator: {} elements overflow the size", count);
        return static_cast<T*>(resource_->allocate(count * sizeof(T), alignof(T)));
    }

    void deallocate(T* memory, std::size_t count) noexcept {
        resource_->deallocate(memory, count * sizeof(T), alignof(T));
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept { return resource_; }

    template <class U>
    [[nodiscard]] friend bool operator==(const ResourceAllocator& a,
                                         const ResourceAllocator<U>& b) noexcept {
        return a.resource() == b.resource() || a.resource()->is_equal(*b.resource());
    }

private:
    std::pmr::memory_resource* resource_;
};

} // namespace degitx
