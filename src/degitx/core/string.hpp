#pragma once

// String: an owning string that keeps up to 23 characters inside its 24 bytes, on every platform
// and with every standard library, and takes the memory of longer ones where it is told.
//
//     String name = "albedo";                        // no heap
//     label.assign(text);                            // reuses the memory label already has
//     label.append_format("{:.1f} ms", frame_time);  // formats straight into it
//     HashMap<String, Texture> textures;             // textures.find("albedo") makes no String
//
//     BasicString<ResourceAllocator<char>> path(&arena);   // from a memory resource
//
// std::string stays the default (ARCHITECTURE 6.3). This one is for code that keeps many short
// strings, must not touch the heap on a hot path, or has to say where the memory comes from:
// std::string holds 15 characters in 32 bytes with MSVC and GCC, and std::pmr::string copies its
// characters when moved between resources (ADR 0028).
//
//   - No allocation without growth: while size() stays within capacity(), only reserve(),
//     shrink_to_fit() and copies touch the allocator. Moving an inline string into one that has a
//     block keeps the block.
//   - Every argument may be a part of the string itself: s.append(s.view()),
//     s = s.view().substr(1).
//   - Always terminated by a NUL that size() does not count. The text may contain NULs.
//   - Reading goes through std::string_view: it converts implicitly, and view() names it for
//     member calls, s.view().find(':'). There is no second copy of that interface here.
//   - Literals convert implicitly; std::string_view and std::string explicitly, as an allocation
//     should be visible. Assignment takes all of them.
//   - Copied implicitly only if the allocator has no state. One bound to an arena would take the
//     copy into the same arena, to dangle after the next rewind: say clone() or clone(allocator).
//   - A moved-from string is empty.
//
// Size overflow is a checked failure; out of memory is what the allocator makes of it. Not
// thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/hash.hpp>
#include <degitx/core/scope_exit.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>

namespace degitx {

template <class Alloc>
class BasicString;

namespace detail {

template <class T>
inline constexpr bool kIsBasicString = false;
template <class Alloc>
inline constexpr bool kIsBasicString<BasicString<Alloc>> = true;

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

} // namespace detail

// The gaps on 32-bit targets are intended (MSVC C4324).
DEGITX_DISABLE_PADDING_WARNING_BEGIN

template <class Alloc = std::allocator<char>>
class BasicString {
    using AllocTraits = std::allocator_traits<Alloc>;

    static_assert(std::is_same_v<typename AllocTraits::value_type, char> &&
                      std::is_same_v<typename AllocTraits::pointer, char*>,
                  "the allocator must hand out char*");
    static_assert(AllocTraits::propagate_on_container_move_assignment::value ||
                      AllocTraits::is_always_equal::value,
                  "the allocator must move with the string (ResourceAllocator instead of "
                  "std::pmr::polymorphic_allocator), or a move would copy the characters");

    static constexpr bool kCopyable = AllocTraits::is_always_equal::value;

public:
    using value_type = char;
    using allocator_type = Alloc;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = char&;
    using const_reference = const char&;
    using pointer = char*;
    using const_pointer = const char*;
    using iterator = char*;
    using const_iterator = const char*;

    // --- Construction ---------------------------------------------------------------------

    BasicString() noexcept(std::is_nothrow_default_constructible_v<Alloc>) = default;

    explicit BasicString(const Alloc& allocator) noexcept : alloc_(allocator) {}

    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): a literal is a string
    BasicString(const char* text, const Alloc& allocator = Alloc())
        : BasicString(std::string_view(text), allocator) {}
    BasicString(std::nullptr_t) = delete;

    explicit BasicString(std::string_view text, const Alloc& allocator = Alloc())
        : alloc_(allocator), rep_(kNotInitialized) {
        if (text.size() <= kInlineCapacity) {
            init_inline(text.data(), text.size());
        } else {
            init_heap(text.data(), text.size());
        }
    }

    BasicString(const BasicString& other)
        requires kCopyable
        : alloc_(other.alloc_), rep_(kNotInitialized) {
        if (other.is_inline()) {
            rep_ = other.rep_;
        } else {
            init_heap(other.rep_.heap.data, other.rep_.heap.size);
        }
    }
    BasicString(const BasicString&)
        requires(!kCopyable)
    = delete; // clone() copies

    BasicString(BasicString&& other) noexcept : alloc_(other.alloc_), rep_(other.rep_) {
        other.rep_ = Rep();
    }

    ~BasicString() { release_heap(); }

    // Keeps the memory of this string if the text fits, like assign().
    BasicString& operator=(const BasicString& other)
        requires kCopyable
    {
        if (this != &other) {
            assign(other.view());
        }
        return *this;
    }
    BasicString& operator=(const BasicString&)
        requires(!kCopyable)
    = delete;

    BasicString& operator=(BasicString&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        if (!is_inline()) {
            if (other.is_inline() && alloc_ == other.alloc_) {
                // All 24 bytes, whatever the size: a block has 32 at least.
                std::memcpy(rep_.heap.data, other.rep_.chars.data(), sizeof(Rep));
                set_heap_size(other.inline_size());
                other.clear();
                return *this;
            }
            release_heap();
        }
        if constexpr (AllocTraits::propagate_on_container_move_assignment::value) {
            alloc_ = other.alloc_;
        }
        // Not std::exchange: its temporary on the stack costs 4 ns with MSVC.
        rep_ = other.rep_;
        other.rep_ = Rep();
        return *this;
    }

    // A literal, a std::string_view, a std::string. A template, so that `s = {}` means an empty
    // string and not a null pointer.
    template <detail::StringViewLike Text>
        requires(!detail::kIsBasicString<Text>)
    BasicString& operator=(const Text& text) {
        assign(text);
        return *this;
    }

    // An explicit copy, with this string's allocator or another one.
    [[nodiscard]] BasicString clone() const { return clone(alloc_); }
    [[nodiscard]] BasicString clone(const Alloc& allocator) const {
        return BasicString(view(), allocator);
    }

    // --- Access ---------------------------------------------------------------------------

    [[nodiscard]] std::string_view view() const noexcept DEGITX_LIFETIMEBOUND {
        if (is_inline()) {
            return {rep_.chars.data(), inline_size()};
        }
        return {rep_.heap.data, rep_.heap.size};
    }
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): like std::string
    [[nodiscard]] operator std::string_view() const noexcept DEGITX_LIFETIMEBOUND { return view(); }

    [[nodiscard]] char* data() noexcept { return is_inline() ? rep_.chars.data() : rep_.heap.data; }
    [[nodiscard]] const char* data() const noexcept {
        return is_inline() ? rep_.chars.data() : rep_.heap.data;
    }
    [[nodiscard]] const char* c_str() const noexcept { return data(); }

    [[nodiscard]] char& operator[](size_type index) noexcept {
        DEGITX_ASSERT(index < size());
        return data()[index];
    }
    [[nodiscard]] const char& operator[](size_type index) const noexcept {
        DEGITX_ASSERT(index < size());
        return data()[index];
    }
    [[nodiscard]] char& front() noexcept { return (*this)[0]; }
    [[nodiscard]] const char& front() const noexcept { return (*this)[0]; }
    [[nodiscard]] char& back() noexcept { return (*this)[size() - 1]; }
    [[nodiscard]] const char& back() const noexcept { return (*this)[size() - 1]; }

    [[nodiscard]] iterator begin() noexcept { return data(); }
    [[nodiscard]] const_iterator begin() const noexcept { return data(); }
    [[nodiscard]] iterator end() noexcept { return data() + size(); }
    [[nodiscard]] const_iterator end() const noexcept { return data() + size(); }

    // --- Capacity -------------------------------------------------------------------------

    [[nodiscard]] Alloc get_allocator() const noexcept { return alloc_; }
    [[nodiscard]] size_type size() const noexcept {
        return is_inline() ? inline_size() : rep_.heap.size;
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    // How many characters fit without an allocation, the terminating NUL not counted.
    [[nodiscard]] size_type capacity() const noexcept {
        return is_inline() ? kInlineCapacity : heap_capacity();
    }
    [[nodiscard]] static constexpr size_type inline_capacity() noexcept { return kInlineCapacity; }
    [[nodiscard]] static constexpr size_type max_size() noexcept {
        return static_cast<size_type>((std::numeric_limits<difference_type>::max)()) - 16;
    }
    // Whether the characters are inside the object, i.e. no block is owned.
    [[nodiscard]] bool is_inline() const noexcept { return tag() < kHeapTag; }

    // Ensures capacity() >= new_capacity.
    void reserve(size_type new_capacity) {
        if (new_capacity > capacity()) {
            reallocate(new_capacity);
        }
    }

    // Gives back unused memory: all of it if the characters fit into the object.
    void shrink_to_fit() {
        if (is_inline()) {
            return;
        }
        const size_type count = rep_.heap.size;
        if (count <= kInlineCapacity) {
            const Heap old = rep_.heap;
            init_inline(old.data, count);
            AllocTraits::deallocate(alloc_, old.data,
                                    static_cast<size_type>(old.capacity & ~kHeapFlag) + 1);
        } else if (block_capacity(count) < heap_capacity()) {
            reallocate(count);
        }
    }

    // --- Modifiers ------------------------------------------------------------------------

    // Keeps the memory.
    void clear() noexcept { set_size(0); }

    void assign(std::string_view text) {
        const size_type count = text.size();
        if (is_inline() && count <= kInlineCapacity) {
            detail::copy_text(rep_.chars.data(), text.data(), count);
            set_inline_size(count);
        } else if (!is_inline() && count <= heap_capacity()) {
            detail::copy_text(rep_.heap.data, text.data(), count);
            set_heap_size(count);
        } else {
            // Longer than the capacity, so it is no part of this string.
            release_heap();
            init_heap(text.data(), count);
        }
    }

    void append(std::string_view text) {
        // The two cases apart, here and in push_back(): after the characters are written, the
        // compiler would have to read the tag again.
        if (is_inline()) {
            const size_type old_size = inline_size();
            if (text.size() <= kInlineCapacity - old_size) {
                detail::copy_text(rep_.chars.data() + old_size, text.data(), text.size());
                set_inline_size(old_size + text.size());
                return;
            }
        } else {
            const size_type old_size = rep_.heap.size;
            if (text.size() <= heap_capacity() - old_size) {
                detail::copy_text(rep_.heap.data + old_size, text.data(), text.size());
                set_heap_size(old_size + text.size());
                return;
            }
        }
        grow_and_append(text.data(), text.size());
    }

    // Formats straight into this string (std::format syntax). An argument may view this string,
    // but not through its c_str(): the terminator is the first character to be overwritten.
    template <class... Args>
    void append_format(std::format_string<Args...> format, Args&&... args) {
        append_vformat(format.get(), std::make_format_args(args...));
    }

    DEGITX_NOINLINE void append_vformat(std::string_view format, std::format_args args) {
        const size_type old_size = size();
        // If a formatter throws, the string is what it was: only the terminator needs repair.
        auto restore = ScopeExit{[this, old_size]() noexcept { set_size(old_size); }};
        detail::CountingOutput::Target room{.position = data() + old_size,
                                            .end = data() + capacity()};
        std::vformat_to(detail::CountingOutput(room), format, args);
        const size_type count = room.total;
        if (count > capacity() - old_size) {
            // Once more, into a block it fits. The old one stays until then: the arguments may
            // refer to it.
            Block next(alloc_, next_capacity(count));
            std::memcpy(next.data, data(), old_size);
            detail::CountingOutput::Target rest{.position = next.data + old_size,
                                                .end = next.data + next.capacity};
            std::vformat_to(detail::CountingOutput(rest), format, args);
            DEGITX_CHECK_MSG(rest.total == count, "a formatter gave two different results");
            adopt(next);
        }
        restore.release();
        set_size(old_size + count);
    }

    void push_back(char c) {
        const unsigned char room = tag();
        if (room < kHeapTag) {
            if (room != 0) {
                const size_type old_size = kInlineCapacity - room;
                rep_.chars[old_size] = c;
                rep_.chars[old_size + 1] = '\0';
                rep_.chars[kInlineCapacity] = static_cast<char>(room - 1);
                return;
            }
        } else {
            const size_type old_size = rep_.heap.size;
            if (old_size < heap_capacity()) {
                rep_.heap.data[old_size] = c;
                set_heap_size(old_size + 1);
                return;
            }
        }
        grow_and_append(&c, 1);
    }

    void pop_back() noexcept {
        DEGITX_ASSERT(!empty());
        set_size(size() - 1);
    }

    BasicString& operator+=(std::string_view text) {
        append(text);
        return *this;
    }
    BasicString& operator+=(char c) {
        push_back(c);
        return *this;
    }

    // Cuts the string or fills it up with `fill`.
    void resize(size_type count, char fill = '\0') {
        const size_type old_size = size();
        if (count > old_size) {
            if (count > capacity()) {
                reallocate(next_capacity(count - old_size));
            }
            std::memset(data() + old_size, static_cast<unsigned char>(fill), count - old_size);
        }
        set_size(count);
    }

    void swap(BasicString& other) noexcept {
        std::swap(alloc_, other.alloc_);
        std::swap(rep_, other.rep_);
    }
    friend void swap(BasicString& a, BasicString& b) noexcept { a.swap(b); }

    // --- Comparison -----------------------------------------------------------------------

    // One template for strings, views and literals: with an overload for each, a literal would
    // convert to two of them.
    template <detail::StringViewLike Text>
    [[nodiscard]] friend bool operator==(const BasicString& a, const Text& b) noexcept {
        return a.view() == static_cast<std::string_view>(b);
    }
    template <detail::StringViewLike Text>
    [[nodiscard]] friend std::strong_ordering operator<=>(const BasicString& a,
                                                          const Text& b) noexcept {
        return a.view() <=> static_cast<std::string_view>(b);
    }

private:
    static_assert(std::endian::native == std::endian::little,
                  "the tag is the highest byte of the capacity");

    static constexpr size_type kInlineCapacity = 23;
    static constexpr unsigned char kHeapTag = 0x80;
    static constexpr std::uint64_t kHeapFlag = std::uint64_t{kHeapTag} << 56U;

    // The same 24 bytes on 32-bit targets, where the pointer and the size leave gaps.
    struct Heap {
        char* data;
        alignas(8) size_type size;
        alignas(8) std::uint64_t capacity; // with kHeapFlag
    };

    // The last byte says which one it is. Inline it holds the unused capacity: 0 when all 23
    // characters are used, which makes it the terminating NUL as well.
    struct NotInitialized {};
    static constexpr NotInitialized kNotInitialized{};
    union Rep {
        // The empty string. In whole words: a string that is moved right after one byte of it was
        // written waits for that byte to reach the cache (a failed store forwarding, 2 ns).
        Rep() noexcept : words{0, 0, std::uint64_t{kInlineCapacity} << 56U} {}
        explicit Rep(NotInitialized /*tag*/) noexcept {}

        Heap heap;
        std::array<char, kInlineCapacity + 1> chars;
        std::array<std::uint64_t, 3> words;
    };
    static_assert(sizeof(Rep) == 24 && sizeof(Heap) == 24);

    // An allocated block that is not the string's yet: freed if formatting into it throws.
    struct Block {
        Block(Alloc& allocator, size_type count)
            : alloc(allocator),
              capacity(block_capacity(count)),
              data(AllocTraits::allocate(allocator, capacity + 1)) {}
        Block(const Block&) = delete;
        Block& operator=(const Block&) = delete;
        Block(Block&&) = delete;
        Block& operator=(Block&&) = delete;
        ~Block() {
            if (data != nullptr) {
                AllocTraits::deallocate(alloc, data, capacity + 1);
            }
        }

        Alloc& alloc;
        size_type capacity;
        char* data;
    };

    // Reads the byte of the object, whichever member of the union is alive.
    [[nodiscard]] unsigned char tag() const noexcept {
        return reinterpret_cast<const unsigned char*>(&rep_)[kInlineCapacity];
    }
    [[nodiscard]] size_type inline_size() const noexcept {
        const size_type room = tag();
        assume_inline(room);
        return kInlineCapacity - room;
    }
    [[nodiscard]] size_type heap_capacity() const noexcept {
        return static_cast<size_type>(rep_.heap.capacity & ~kHeapFlag);
    }

    // Tells the compiler what the tag implies. Otherwise GCC sees inline sizes below zero or above
    // the buffer and warns about the copies made with them, in the code of the user too.
    static void assume_inline(size_type count) noexcept {
        if (count > kInlineCapacity) {
            DEGITX_ASSUME_UNREACHABLE();
        }
    }

    void set_size(size_type count) noexcept {
        if (is_inline()) {
            set_inline_size(count);
        } else {
            set_heap_size(count);
        }
    }
    void set_inline_size(size_type count) noexcept {
        assume_inline(count);
        rep_.chars[count] = '\0';
        rep_.chars[kInlineCapacity] = static_cast<char>(kInlineCapacity - count);
    }
    void set_heap_size(size_type count) noexcept {
        rep_.heap.size = count;
        rep_.heap.data[count] = '\0';
    }

    // Blocks are multiples of 16 bytes with the NUL: what a heap would round them up to anyway.
    [[nodiscard]] static size_type block_capacity(size_type count) {
        DEGITX_CHECK_MSG(count <= max_size(), "String: {} characters exceed max_size()", count);
        return count | 15U;
    }

    // Capacity for `extra` more characters: geometric growth, never below what is required.
    [[nodiscard]] size_type next_capacity(size_type extra) const {
        const size_type count = size();
        DEGITX_CHECK_MSG(extra <= max_size() - count, "String: size overflow");
        const size_type current = capacity();
        const size_type doubled = current > max_size() / 2 ? max_size() : current * 2;
        return (std::max)(count + extra, doubled);
    }

    // Makes `next` the storage; the caller sets the size.
    void adopt(Block& next) noexcept {
        release_heap();
        rep_.heap = Heap{.data = std::exchange(next.data, nullptr),
                         .size = 0,
                         .capacity = next.capacity | kHeapFlag};
    }

    // These take a pointer and a size, not a std::string_view: MSVC passes one in memory, written
    // in halves and read as a whole, which stalls (4 ns).

    // `count` is at most kInlineCapacity. Puts the words together in registers and writes each
    // once: storing overlapping pieces into the object costs 4 ns when the same place on the stack
    // is written again and again, as in a loop with a local string.
    void init_inline(const char* text, size_type count) noexcept {
        const auto load = [text](size_type at, auto word) {
            std::memcpy(&word, text + at, sizeof(word));
            return std::uint64_t{word};
        };
        // The last 8 bytes of the text, moved down over those that an earlier word has. Two shifts,
        // because one by 64 is undefined.
        const auto load_rest = [&load, count](size_type end) {
            return load(count - 8, std::uint64_t{}) >> 8U >> (8 * (end - 1 - count));
        };
        std::uint64_t first = 0;
        std::uint64_t second = 0;
        std::uint64_t third = std::uint64_t{kInlineCapacity - count} << 56U;
        if (count >= 16) {
            first = load(0, std::uint64_t{});
            second = load(8, std::uint64_t{});
            third |= load_rest(24);
        } else if (count >= 8) {
            first = load(0, std::uint64_t{});
            second = load_rest(16);
        } else if (count >= 4) {
            first = load(0, std::uint32_t{}) | load(count - 4, std::uint32_t{})
                                                   << (8 * (count - 4));
        } else if (count > 0) {
            first = load(0, std::uint8_t{}) | load(count / 2, std::uint8_t{}) << (8 * (count / 2)) |
                    load(count - 1, std::uint8_t{}) << (8 * (count - 1));
        }
        rep_.words[0] = first;
        rep_.words[1] = second;
        rep_.words[2] = third;
    }

    DEGITX_NOINLINE void init_heap(const char* text, size_type count) {
        const size_type block = block_capacity(count);
        char* const memory = AllocTraits::allocate(alloc_, block + 1);
        std::memcpy(memory, text, count);
        memory[count] = '\0';
        rep_.heap = Heap{.data = memory, .size = count, .capacity = block | kHeapFlag};
    }

    DEGITX_NOINLINE void reallocate(size_type new_capacity) {
        const size_type count = size();
        Block next(alloc_, new_capacity);
        std::memcpy(next.data, data(), count);
        adopt(next);
        set_size(count);
    }

    // `text` may be a part of this string, so the old block goes last.
    DEGITX_NOINLINE void grow_and_append(const char* text, size_type extra) {
        const size_type count = size();
        Block next(alloc_, next_capacity(extra));
        std::memcpy(next.data, data(), count);
        std::memcpy(next.data + count, text, extra);
        adopt(next);
        set_size(count + extra);
    }

    // Leaves an empty inline string.
    void release_heap() noexcept {
        if (!is_inline()) {
            AllocTraits::deallocate(alloc_, rep_.heap.data, heap_capacity() + 1);
            rep_ = Rep();
        }
    }

    DEGITX_NO_UNIQUE_ADDRESS Alloc alloc_{};
    Rep rep_;
};

DEGITX_DISABLE_PADDING_WARNING_END

using String = BasicString<>;

static_assert(sizeof(String) == 24);

// Equal text hashes equally, whatever type holds it.
template <class Alloc>
struct Hash<BasicString<Alloc>> : Hash<std::string_view> {};

} // namespace degitx

template <class Alloc>
struct std::formatter<degitx::BasicString<Alloc>> : std::formatter<std::string_view> {
    template <class Context>
    auto format(const degitx::BasicString<Alloc>& text, Context& context) const {
        return std::formatter<std::string_view>::format(text.view(), context);
    }
};
