#pragma once

// FixedBitSet<N>: N bits inside the object, for sets whose size is known at compile time: a mask of
// component types, of keys held down, of enum values.
//
//     FixedBitSet<256> required, present;
//     required.set(kTransform);
//     if (required.is_subset_of(present)) ...
//
// Over std::bitset it adds what such masks are for: walking the set bits a word at a time
// (for_each_set, find_next), is_subset_of() and intersects() without a temporary, words() to hash
// or store, and constexpr. BitSet is the same with a size chosen at run time, and has the wire
// forms.
//
// Trivially copyable; the unused bits of the last word are always zero, so equal sets are equal
// word by word. Index preconditions (i < N) are DEGITX_ASSERTs. Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/detail/bit_words.hpp>

#include <array>
#include <cstddef>
#include <functional>
#include <span>

namespace degitx {

template <std::size_t N>
class FixedBitSet {
    static_assert(N > 0, "FixedBitSet: a set of no bits");
    static constexpr std::size_t kWords = detail::bit_words::word_count(N);

public:
    using Word = detail::bit_words::Word;
    static constexpr std::size_t kWordBits = detail::bit_words::kWordBits;
    // Returned by the find functions when there is no such bit.
    static constexpr std::size_t npos = detail::bit_words::kNone;

    // Every bit is clear.
    constexpr FixedBitSet() noexcept = default;

    [[nodiscard]] static constexpr std::size_t size() noexcept { return N; }

    // --- Single bits ------------------------------------------------------------------------

    [[nodiscard]] constexpr bool test(std::size_t index) const noexcept {
        DEGITX_ASSERT(index < N);
        return ((words_[index / kWordBits] >> (index % kWordBits)) & 1U) != 0;
    }
    [[nodiscard]] constexpr bool operator[](std::size_t index) const noexcept {
        return test(index);
    }

    constexpr void set(std::size_t index) noexcept {
        DEGITX_ASSERT(index < N);
        words_[index / kWordBits] |= detail::bit_words::bit(index);
    }
    constexpr void set(std::size_t index, bool value) noexcept {
        if (value) {
            set(index);
        } else {
            reset(index);
        }
    }
    constexpr void reset(std::size_t index) noexcept {
        DEGITX_ASSERT(index < N);
        words_[index / kWordBits] &= ~detail::bit_words::bit(index);
    }
    constexpr void flip(std::size_t index) noexcept {
        DEGITX_ASSERT(index < N);
        words_[index / kWordBits] ^= detail::bit_words::bit(index);
    }

    // --- All bits ---------------------------------------------------------------------------

    constexpr void set_all() noexcept {
        words_.fill(~Word{0});
        words_.back() &= detail::bit_words::last_word_mask(N);
    }
    constexpr void reset_all() noexcept { words_.fill(0); }

    [[nodiscard]] constexpr std::size_t count() const noexcept {
        return detail::bit_words::count(words());
    }
    [[nodiscard]] constexpr bool all() const noexcept { return find_first_unset() == npos; }
    [[nodiscard]] constexpr bool any() const noexcept { return detail::bit_words::any(words()); }
    [[nodiscard]] constexpr bool none() const noexcept { return !any(); }

    // --- Search -----------------------------------------------------------------------------

    // The first set bit at or after `from`, or npos.
    [[nodiscard]] constexpr std::size_t find_next(std::size_t from) const noexcept {
        return detail::bit_words::find<false>(words(), N, from);
    }
    [[nodiscard]] constexpr std::size_t find_first() const noexcept { return find_next(0); }
    // The first clear bit at or after `from`, or npos.
    [[nodiscard]] constexpr std::size_t find_next_unset(std::size_t from) const noexcept {
        return detail::bit_words::find<true>(words(), N, from);
    }
    [[nodiscard]] constexpr std::size_t find_first_unset() const noexcept {
        return find_next_unset(0);
    }

    // Calls fn(index) for every set bit, in increasing order.
    template <class Fn>
    constexpr void for_each_set(Fn fn) const {
        detail::bit_words::for_each_set(words(), fn);
    }

    // --- Set operations ---------------------------------------------------------------------

    constexpr FixedBitSet& operator&=(const FixedBitSet& other) noexcept {
        detail::bit_words::combine(std::span(words_), other.words(), std::bit_and<>{});
        return *this;
    }
    constexpr FixedBitSet& operator|=(const FixedBitSet& other) noexcept {
        detail::bit_words::combine(std::span(words_), other.words(), std::bit_or<>{});
        return *this;
    }
    constexpr FixedBitSet& operator^=(const FixedBitSet& other) noexcept {
        detail::bit_words::combine(std::span(words_), other.words(), std::bit_xor<>{});
        return *this;
    }
    // Clears every bit that is set in `other` (this & ~other).
    constexpr FixedBitSet& subtract(const FixedBitSet& other) noexcept {
        detail::bit_words::combine(std::span(words_), other.words(),
                                   [](Word a, Word b) { return a & ~b; });
        return *this;
    }

    [[nodiscard]] friend constexpr FixedBitSet operator&(FixedBitSet a,
                                                         const FixedBitSet& b) noexcept {
        a &= b;
        return a;
    }
    [[nodiscard]] friend constexpr FixedBitSet operator|(FixedBitSet a,
                                                         const FixedBitSet& b) noexcept {
        a |= b;
        return a;
    }
    [[nodiscard]] friend constexpr FixedBitSet operator^(FixedBitSet a,
                                                         const FixedBitSet& b) noexcept {
        a ^= b;
        return a;
    }

    // Whether some bit is set in both.
    [[nodiscard]] constexpr bool intersects(const FixedBitSet& other) const noexcept {
        return detail::bit_words::intersects(words(), other.words());
    }
    // Whether every bit set here is also set in `other`.
    [[nodiscard]] constexpr bool is_subset_of(const FixedBitSet& other) const noexcept {
        return detail::bit_words::is_subset(words(), other.words());
    }

    [[nodiscard]] friend constexpr bool operator==(const FixedBitSet& a,
                                                   const FixedBitSet& b) noexcept {
        return detail::bit_words::equal(a.words(), b.words());
    }

    // The words, lowest bits first; the unused bits of the last word are zero.
    [[nodiscard]] constexpr std::span<const Word, kWords> words() const noexcept { return words_; }

private:
    std::array<Word, kWords> words_{};
};

} // namespace degitx
