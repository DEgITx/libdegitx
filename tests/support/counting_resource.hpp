#pragma once

// A memory resource that counts: how often a container asked for memory, and how much it still
// holds.

#include <cstddef>
#include <memory_resource>

namespace degitx::test {

// new_delete_resource with counters. Not thread-safe.
class CountingResource final : public std::pmr::memory_resource {
public:
    int allocations = 0;
    std::ptrdiff_t bytes = 0; // allocated and not returned yet

private:
    void* do_allocate(std::size_t size, std::size_t alignment) override {
        ++allocations;
        bytes += static_cast<std::ptrdiff_t>(size);
        return std::pmr::new_delete_resource()->allocate(size, alignment);
    }
    void do_deallocate(void* memory, std::size_t size, std::size_t alignment) override {
        bytes -= static_cast<std::ptrdiff_t>(size);
        std::pmr::new_delete_resource()->deallocate(memory, size, alignment);
    }
    [[nodiscard]] bool do_is_equal(const memory_resource& other) const noexcept override {
        return this == &other;
    }
};

} // namespace degitx::test
