#pragma once

// BitSet: a set of bits whose size is chosen at run time, packed 64 to a word.
//
// For "yes/no" state over thousands of items: which pieces of a torrent a peer has, which slots
// are taken, which entities have a component. A bool per item costs eight times the cache it
// needs; FixedBitSet has its size in the type (and no heap), and std::vector<bool> cannot walk the
// set bits a word at a time. Here count(), all(), find_next() and for_each_set() go a word at a
// time, skipping words of zeros.
//
// Bits past size() in the last word are always zero, so whole-word operations need no masking
// and equal sets compare equal word by word.
//
// The wire form (ADR 0022) is (size() + 7) / 8 bytes, bit i in byte i / 8, in one of two orders:
// BitOrder::msb_first is BitTorrent's `bitfield` message (BEP 3: the high bit of the first byte
// is piece 0), BitOrder::lsb_first is the order of the words themselves on a little-endian
// machine. from_bytes() is strict: the byte count must match and the spare bits of the last byte
// must be zero, so a peer that sends anything else is caught, not silently trimmed.
//
// Index preconditions (i < size()) are DEGITX_ASSERTs; set operations between sets of different
// sizes are a checked failure. Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/detail/bit_words.hpp>
#include <degitx/core/endian.hpp>
#include <degitx/core/result.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <vector>

namespace degitx {

// Where bit i of a set lives inside byte i / 8 of its wire form.
enum class BitOrder : std::uint8_t {
    lsb_first, // mask 1 << (i % 8)
    msb_first, // mask 0x80 >> (i % 8): BitTorrent's bitfield
};

class BitSet {
public:
    using Word = detail::bit_words::Word;
    static constexpr std::size_t kWordBits = detail::bit_words::kWordBits;
    // Returned by the find functions when there is no such bit.
    static constexpr std::size_t npos = detail::bit_words::kNone;

    BitSet() noexcept = default;
    explicit BitSet(std::size_t size, bool value = false) { resize(size, value); }

    // --- Size -------------------------------------------------------------------------------

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

    // Changes the number of bits; added bits take `value`, existing bits keep theirs.
    void resize(std::size_t size, bool value = false) {
        const std::size_t old_size = size_;
        if (value && size > old_size && old_size % kWordBits != 0) {
            words_.back() |= ~Word{0} << (old_size % kWordBits); // the rest of the old last word
        }
        // Grown with insert, not resize(n, value): GCC 15 (-O3) inlines resize's reallocation
        // into a caller that knows the size and warns (-Warray-bounds) about a copy past the end.
        const std::size_t new_words = detail::bit_words::word_count(size);
        if (new_words > words_.size()) {
            words_.insert(words_.end(), new_words - words_.size(), value ? ~Word{0} : Word{0});
        } else {
            words_.resize(new_words);
        }
        size_ = size;
        clear_unused_bits();
    }

    // Removes every bit (size() becomes 0); keeps the memory.
    void clear() noexcept {
        words_.clear();
        size_ = 0;
    }

    void shrink_to_fit() { words_.shrink_to_fit(); }

    // --- Single bits ------------------------------------------------------------------------

    [[nodiscard]] bool test(std::size_t index) const noexcept {
        DEGITX_ASSERT(index < size_);
        return ((words_[index / kWordBits] >> (index % kWordBits)) & 1U) != 0;
    }
    [[nodiscard]] bool operator[](std::size_t index) const noexcept { return test(index); }

    void set(std::size_t index) noexcept {
        DEGITX_ASSERT(index < size_);
        words_[index / kWordBits] |= detail::bit_words::bit(index);
    }
    void set(std::size_t index, bool value) noexcept {
        if (value) {
            set(index);
        } else {
            reset(index);
        }
    }
    void reset(std::size_t index) noexcept {
        DEGITX_ASSERT(index < size_);
        words_[index / kWordBits] &= ~detail::bit_words::bit(index);
    }
    void flip(std::size_t index) noexcept {
        DEGITX_ASSERT(index < size_);
        words_[index / kWordBits] ^= detail::bit_words::bit(index);
    }

    // --- All bits ---------------------------------------------------------------------------

    void set_all() noexcept {
        std::ranges::fill(words_, ~Word{0});
        clear_unused_bits();
    }
    void reset_all() noexcept { std::ranges::fill(words_, Word{0}); }
    void flip_all() noexcept {
        for (Word& word : words_) {
            word = ~word;
        }
        clear_unused_bits();
    }

    // Number of set bits.
    [[nodiscard]] std::size_t count() const noexcept { return detail::bit_words::count(words()); }
    // Whether every bit is set (true for an empty set).
    [[nodiscard]] bool all() const noexcept { return find_first_unset() == npos; }
    [[nodiscard]] bool any() const noexcept { return detail::bit_words::any(words()); }
    [[nodiscard]] bool none() const noexcept { return !any(); }

    // --- Search -----------------------------------------------------------------------------

    // The first set bit at or after `from`, or npos.
    [[nodiscard]] std::size_t find_next(std::size_t from) const noexcept {
        return detail::bit_words::find<false>(words(), size_, from);
    }
    [[nodiscard]] std::size_t find_first() const noexcept {
        return detail::bit_words::find<false>(words(), size_, 0);
    }
    // The first clear bit at or after `from`, or npos: "the first piece I still need".
    [[nodiscard]] std::size_t find_next_unset(std::size_t from) const noexcept {
        return detail::bit_words::find<true>(words(), size_, from);
    }
    [[nodiscard]] std::size_t find_first_unset() const noexcept {
        return detail::bit_words::find<true>(words(), size_, 0);
    }

    // Calls fn(index) for every set bit, in increasing order. fn must not resize the set.
    template <class Fn>
    void for_each_set(Fn fn) const {
        detail::bit_words::for_each_set(words(), fn);
    }

    // --- Set operations (both sets must have the same size) ---------------------------------

    BitSet& operator&=(const BitSet& other) noexcept {
        check_same_size(other);
        detail::bit_words::combine(std::span(words_), other.words(), std::bit_and<>{});
        return *this;
    }
    BitSet& operator|=(const BitSet& other) noexcept {
        check_same_size(other);
        detail::bit_words::combine(std::span(words_), other.words(), std::bit_or<>{});
        return *this;
    }
    BitSet& operator^=(const BitSet& other) noexcept {
        check_same_size(other);
        detail::bit_words::combine(std::span(words_), other.words(), std::bit_xor<>{});
        return *this;
    }
    // Clears every bit that is set in `other` (this & ~other).
    BitSet& subtract(const BitSet& other) noexcept {
        check_same_size(other);
        detail::bit_words::combine(std::span(words_), other.words(),
                                   [](Word a, Word b) { return a & ~b; });
        return *this;
    }

    // Not `return a &= b`: that returns a reference, so the result would be a copy of `a`.
    [[nodiscard]] friend BitSet operator&(BitSet a, const BitSet& b) noexcept {
        a &= b;
        return a;
    }
    [[nodiscard]] friend BitSet operator|(BitSet a, const BitSet& b) noexcept {
        a |= b;
        return a;
    }
    [[nodiscard]] friend BitSet operator^(BitSet a, const BitSet& b) noexcept {
        a ^= b;
        return a;
    }

    // Whether some bit is set in both: "does the peer have a piece I do not?" is
    // `theirs.intersects(~mine)`, or without a copy, `!theirs.is_subset_of(mine)`.
    [[nodiscard]] bool intersects(const BitSet& other) const noexcept {
        check_same_size(other);
        return detail::bit_words::intersects(words(), other.words());
    }
    // Whether every bit set here is also set in `other`.
    [[nodiscard]] bool is_subset_of(const BitSet& other) const noexcept {
        check_same_size(other);
        return detail::bit_words::is_subset(words(), other.words());
    }

    [[nodiscard]] friend bool operator==(const BitSet& a, const BitSet& b) noexcept {
        return a.size_ == b.size_ && a.words_ == b.words_;
    }

    // The words, lowest bits first; the unused bits of the last word are zero.
    [[nodiscard]] std::span<const Word> words() const noexcept { return words_; }

    // --- Wire form --------------------------------------------------------------------------

    // (size() + 7) / 8.
    [[nodiscard]] std::size_t byte_size() const noexcept {
        return (size_ / 8) + (size_ % 8 != 0 ? 1 : 0);
    }

    // Writes the wire form; `out` must hold exactly byte_size() bytes.
    void write_bytes(std::span<std::byte> out, BitOrder order) const noexcept {
        DEGITX_CHECK_MSG(out.size() == byte_size(), "BitSet: {} bytes for {} bits", out.size(),
                         size_);
        std::size_t offset = 0;
        for (const Word word : words_) {
            const Word wire = order == BitOrder::msb_first ? reverse_bits_in_bytes(word) : word;
            const std::size_t count = (std::min)(sizeof(Word), out.size() - offset);
            if (count == sizeof(Word)) {
                write_le(out.data() + offset, wire);
            } else {
                for (std::size_t i = 0; i < count; ++i) {
                    out[offset + i] = static_cast<std::byte>(wire >> (8 * i));
                }
            }
            offset += count;
        }
    }

    [[nodiscard]] std::vector<std::byte> to_bytes(BitOrder order) const {
        std::vector<std::byte> out(byte_size());
        write_bytes(out, order);
        return out;
    }

    // Reads `size` bits from their wire form (untrusted input). Errors: Errc::limit_exceeded if
    // `size` does not fit in memory on this target, Errc::parse_error if `bytes` is not exactly
    // (size + 7) / 8 bytes or a spare bit of the last byte is set.
    [[nodiscard]] static Result<BitSet> from_bytes(std::span<const std::byte> bytes,
                                                   std::uint64_t size, BitOrder order) {
        if (size > (std::numeric_limits<std::size_t>::max)() - (kWordBits - 1)) {
            return Error(Errc::limit_exceeded, "bit count too large for this target");
        }
        const std::uint64_t expected_bytes = (size / 8) + (size % 8 != 0 ? 1 : 0);
        if (bytes.size() != expected_bytes) {
            return Error(Errc::parse_error, "byte count does not match the bit count");
        }
        BitSet result;
        result.size_ = static_cast<std::size_t>(size);
        result.words_.resize(detail::bit_words::word_count(result.size_));
        std::size_t offset = 0;
        for (Word& word : result.words_) {
            const std::size_t count = (std::min)(sizeof(Word), bytes.size() - offset);
            Word wire = 0;
            if (count == sizeof(Word)) {
                wire = read_le<Word>(bytes.data() + offset);
            } else {
                for (std::size_t i = 0; i < count; ++i) {
                    wire |= Word{static_cast<std::uint8_t>(bytes[offset + i])} << (8 * i);
                }
            }
            word = order == BitOrder::msb_first ? reverse_bits_in_bytes(wire) : wire;
            offset += count;
        }
        if (result.size_ % kWordBits != 0 &&
            (result.words_.back() & ~detail::bit_words::last_word_mask(result.size_)) != 0) {
            return Error(Errc::parse_error, "spare bits after the last bit are set");
        }
        return result;
    }

private:
    void clear_unused_bits() noexcept {
        if (!words_.empty()) {
            words_.back() &= detail::bit_words::last_word_mask(size_);
        }
    }
    void check_same_size(const BitSet& other) const noexcept {
        DEGITX_CHECK_MSG(size_ == other.size_, "BitSet: sizes differ ({} and {})", size_,
                         other.size_);
    }

    // Mirrors the bits inside each byte: the msb_first wire order of a word.
    [[nodiscard]] static constexpr Word reverse_bits_in_bytes(Word x) noexcept {
        x = ((x >> 4) & 0x0f0f0f0f0f0f0f0fULL) | ((x & 0x0f0f0f0f0f0f0f0fULL) << 4);
        x = ((x >> 2) & 0x3333333333333333ULL) | ((x & 0x3333333333333333ULL) << 2);
        x = ((x >> 1) & 0x5555555555555555ULL) | ((x & 0x5555555555555555ULL) << 1);
        return x;
    }

    std::vector<Word> words_;
    std::size_t size_ = 0;
};

} // namespace degitx
