#pragma once

// Bits packed 64 to a word: what BitSet and FixedBitSet do to the words they hold. Bits past the
// size of the set are zero in the last word, before and after every function here. Not API.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace degitx::detail::bit_words {

using Word = std::uint64_t;
inline constexpr std::size_t kWordBits = 64;
inline constexpr std::size_t kNone = (std::numeric_limits<std::size_t>::max)();

[[nodiscard]] constexpr std::size_t word_count(std::size_t bits) noexcept {
    return (bits / kWordBits) + (bits % kWordBits != 0 ? 1 : 0);
}
[[nodiscard]] constexpr Word bit(std::size_t index) noexcept {
    return Word{1} << (index % kWordBits);
}
// The used bits of the last word of a set of `size` bits.
[[nodiscard]] constexpr Word last_word_mask(std::size_t size) noexcept {
    const std::size_t used = size % kWordBits;
    return used == 0 ? ~Word{0} : (Word{1} << used) - 1;
}

template <std::size_t Extent>
[[nodiscard]] constexpr std::size_t count(std::span<const Word, Extent> words) noexcept {
    std::size_t total = 0;
    for (const Word word : words) {
        total += static_cast<std::size_t>(std::popcount(word));
    }
    return total;
}

template <std::size_t Extent>
[[nodiscard]] constexpr bool any(std::span<const Word, Extent> words) noexcept {
    return std::ranges::any_of(words, [](Word word) { return word != 0; });
}

// The first set (or clear) bit at or after `from` in a set of `size` bits, or kNone.
template <bool Unset, std::size_t Extent>
[[nodiscard]] constexpr std::size_t find(std::span<const Word, Extent> words, std::size_t size,
                                         std::size_t from) noexcept {
    if (from >= size) {
        return kNone;
    }
    std::size_t w = from / kWordBits;
    Word word = (Unset ? ~words[w] : words[w]) & (~Word{0} << (from % kWordBits));
    while (word == 0) {
        if (++w == words.size()) {
            return kNone;
        }
        word = Unset ? ~words[w] : words[w];
    }
    const std::size_t index = (w * kWordBits) + static_cast<std::size_t>(std::countr_zero(word));
    // A clear bit found past the size is an unused bit of the last word.
    return index < size ? index : kNone;
}

// Calls fn(index) for every set bit, in increasing order.
template <std::size_t Extent, class Fn>
constexpr void for_each_set(std::span<const Word, Extent> words, Fn& fn) {
    for (std::size_t w = 0; w < words.size(); ++w) {
        const std::size_t base = w * kWordBits;
        for (Word word = words[w]; word != 0; word &= word - 1) {
            fn(base + static_cast<std::size_t>(std::countr_zero(word)));
        }
    }
}

// Two sets of the same size: their words are combined with `op`, or tested pair by pair.
template <std::size_t Extent, class Op>
constexpr void combine(std::span<Word, Extent> a, std::span<const Word, Extent> b, Op op) noexcept {
    for (std::size_t w = 0; w < a.size(); ++w) {
        a[w] = op(a[w], b[w]);
    }
}
// A loop, not std::ranges::equal: that is a call to memcmp, which costs more than the comparison
// itself for the few words of a FixedBitSet.
template <std::size_t Extent>
[[nodiscard]] constexpr bool equal(std::span<const Word, Extent> a,
                                   std::span<const Word, Extent> b) noexcept {
    for (std::size_t w = 0; w < a.size(); ++w) {
        if (a[w] != b[w]) {
            return false;
        }
    }
    return true;
}
template <std::size_t Extent>
[[nodiscard]] constexpr bool intersects(std::span<const Word, Extent> a,
                                        std::span<const Word, Extent> b) noexcept {
    for (std::size_t w = 0; w < a.size(); ++w) {
        if ((a[w] & b[w]) != 0) {
            return true;
        }
    }
    return false;
}
template <std::size_t Extent>
[[nodiscard]] constexpr bool is_subset(std::span<const Word, Extent> a,
                                       std::span<const Word, Extent> b) noexcept {
    for (std::size_t w = 0; w < a.size(); ++w) {
        if ((a[w] & ~b[w]) != 0) {
            return false;
        }
    }
    return true;
}

} // namespace degitx::detail::bit_words
