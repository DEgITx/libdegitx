#pragma once

// Private: address space reserved without memory behind it, and pages of it given memory and taken
// back. Implemented in virtual_memory_windows.cpp / virtual_memory_posix.cpp.

#include <cstddef>

namespace degitx::detail {

// The unit of commit and decommit: addresses and sizes are multiples of it.
[[nodiscard]] std::size_t virtual_page_size() noexcept;

// Address space of `size` bytes (a multiple of the page size), inaccessible until committed. Null
// if there is not that much.
[[nodiscard]] std::byte* virtual_reserve(std::size_t size) noexcept;

// Makes reserved pages usable; they read as zeros. False if the system is out of memory.
[[nodiscard]] bool virtual_commit(std::byte* address, std::size_t size) noexcept;

// Returns the memory of the pages to the system; the address space stays reserved.
void virtual_decommit(std::byte* address, std::size_t size) noexcept;

// Returns a whole reservation, exactly as virtual_reserve() gave it.
void virtual_release(std::byte* address, std::size_t size) noexcept;

} // namespace degitx::detail
