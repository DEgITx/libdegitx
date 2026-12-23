#pragma once

// Private: marks memory that an allocator holds but has not handed out, so that AddressSanitizer
// reports a use of it. Nothing in other builds.

#include <degitx/core/compiler.hpp>

#include <cstddef>

#if DEGITX_ASAN_ENABLED
#include <sanitizer/asan_interface.h>
#endif

namespace degitx::detail {

inline void poison(const void* memory, std::size_t size) noexcept {
#if DEGITX_ASAN_ENABLED
    if (size != 0) {
        ASAN_POISON_MEMORY_REGION(memory, size);
    }
#else
    static_cast<void>(memory);
    static_cast<void>(size);
#endif
}

inline void unpoison(const void* memory, std::size_t size) noexcept {
#if DEGITX_ASAN_ENABLED
    if (size != 0) {
        ASAN_UNPOISON_MEMORY_REGION(memory, size);
    }
#else
    static_cast<void>(memory);
    static_cast<void>(size);
#endif
}

} // namespace degitx::detail
