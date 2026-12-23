#pragma once

// What String and FixedString have in common.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string_view>

namespace degitx::detail {

template <class T>
concept StringViewLike = std::convertible_to<const T&, std::string_view>;

// memmove. Up to 24 bytes go without a call: two or three moves of a fixed size, overlapping each
// other, cover any length, and everything is read before anything is written.
inline void copy_text(char* to, const char* from, std::size_t size) noexcept {
    if (size > 24) {
        std::memmove(to, from, size);
    } else if (size >= 8) {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        std::memcpy(&first, from, 8);
        std::memcpy(&last, from + size - 8, 8);
        if (size > 16) {
            std::uint64_t middle = 0;
            std::memcpy(&middle, from + 8, 8);
            std::memcpy(to + 8, &middle, 8);
        }
        std::memcpy(to, &first, 8);
        std::memcpy(to + size - 8, &last, 8);
    } else if (size >= 4) {
        std::uint32_t first = 0;
        std::uint32_t last = 0;
        std::memcpy(&first, from, 4);
        std::memcpy(&last, from + size - 4, 4);
        std::memcpy(to, &first, 4);
        std::memcpy(to + size - 4, &last, 4);
    } else if (size > 0) {
        const char first = from[0];
        const char middle = from[size / 2];
        const char last = from[size - 1];
        to[0] = first;
        to[size / 2] = middle;
        to[size - 1] = last;
    }
}

// The output iterator of append_format: writes what fits and counts the rest.
class CountingOutput {
public:
    struct Target {
        char* position = nullptr;
        char* end = nullptr;
        std::size_t total = 0;
    };

    using iterator_category = std::output_iterator_tag;
    using value_type = void;
    using difference_type = std::ptrdiff_t;
    using pointer = void;
    using reference = void;

    explicit CountingOutput(Target& target) noexcept : target_(&target) {}

    CountingOutput& operator=(char c) noexcept {
        if (target_->position != target_->end) {
            *target_->position++ = c;
        }
        ++target_->total;
        return *this;
    }
    CountingOutput& operator*() noexcept { return *this; }
    CountingOutput& operator++() noexcept { return *this; }
    CountingOutput operator++(int) noexcept { return *this; }

private:
    Target* target_;
};

} // namespace degitx::detail
