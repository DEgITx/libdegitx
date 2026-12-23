#pragma once

// FixedString<N>: text of at most N characters inside the object. It never allocates; what does not
// fit is cut off, and truncated() says so.
//
//     FixedString<63> label;
//     label.append_format("{:.1f} ms", frame_time);
//     draw(label);                                    // converts to std::string_view
//
//     FixedString<511> url;
//     url.append(base).append("?key=").append(key);
//     if (url.truncated()) { ... }                    // a cut URL is of no use
//
// For captions, names in fixed records, messages on their way through a queue: text with a natural
// limit, where losing the end is better than an allocation. Text that must stay whole belongs into
// String or std::string.
//
//   - The text is always a prefix of what it would be with enough room: after the first cut
//     nothing is appended any more, until clear() or an assignment.
//   - The cut never splits a UTF-8 sequence, not even one appended byte by byte: valid text stays
//     valid. Hence it can be up to 3 bytes shorter than N.
//   - Always terminated by a NUL that size() does not count.
//   - Every argument may be a part of the string itself.
//   - Trivially copyable: all of it is copied, whatever the size of the text.
//   - Comparison and hash are those of the text; truncated() is no part of the value.
//   - Literals convert implicitly; std::string_view and std::string explicitly, as the text may be
//     cut. Assignment takes all of them.
//
// Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/detail/text.hpp>
#include <degitx/core/hash.hpp>
#include <degitx/core/scope_exit.hpp>
#include <degitx/core/utf8.hpp>

#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <string_view>
#include <type_traits>

namespace degitx {

template <std::size_t N>
class FixedString {
    static_assert(N > 0 && N < (std::numeric_limits<std::uint32_t>::max)());

public:
    using value_type = char;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = char&;
    using const_reference = const char&;
    using pointer = char*;
    using const_pointer = const char*;
    using iterator = char*;
    using const_iterator = const char*;

    // Only the terminator is written: a large one costs no more than a small one.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,hicpp-member-init)
    FixedString() noexcept { text_[0] = '\0'; }

    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): a literal is a string
    FixedString(const char* text) noexcept : FixedString(std::string_view(text)) {}
    FixedString(std::nullptr_t) = delete;

    explicit FixedString(std::string_view text) noexcept : FixedString() { append(text); }

    // A literal, a std::string_view, a std::string, a FixedString of another size. A template, so
    // that `s = {}` means an empty string and not a null pointer.
    template <detail::StringViewLike Text>
        requires(!std::same_as<Text, FixedString>)
    FixedString& operator=(const Text& text) noexcept {
        assign(text);
        return *this;
    }

    // --- Access ---------------------------------------------------------------------------

    [[nodiscard]] std::string_view view() const noexcept DEGITX_LIFETIMEBOUND {
        return {text_.data(), size()};
    }
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): like std::string
    [[nodiscard]] operator std::string_view() const noexcept DEGITX_LIFETIMEBOUND { return view(); }

    [[nodiscard]] char* data() noexcept { return text_.data(); }
    [[nodiscard]] const char* data() const noexcept { return text_.data(); }
    [[nodiscard]] const char* c_str() const noexcept { return text_.data(); }

    [[nodiscard]] char& operator[](size_type index) noexcept {
        DEGITX_ASSERT(index < size());
        return text_[index];
    }
    [[nodiscard]] const char& operator[](size_type index) const noexcept {
        DEGITX_ASSERT(index < size());
        return text_[index];
    }
    [[nodiscard]] char& front() noexcept { return (*this)[0]; }
    [[nodiscard]] const char& front() const noexcept { return (*this)[0]; }
    [[nodiscard]] char& back() noexcept { return (*this)[size() - 1]; }
    [[nodiscard]] const char& back() const noexcept { return (*this)[size() - 1]; }

    [[nodiscard]] iterator begin() noexcept { return data(); }
    [[nodiscard]] const_iterator begin() const noexcept { return data(); }
    [[nodiscard]] iterator end() noexcept { return data() + size(); }
    [[nodiscard]] const_iterator end() const noexcept { return data() + size(); }

    [[nodiscard]] size_type size() const noexcept {
        const size_type count = size_;
        // Otherwise GCC sees sizes beyond the array and warns, in the code of the user too.
        if (count > N) {
            DEGITX_ASSUME_UNREACHABLE();
        }
        return count;
    }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] static constexpr size_type capacity() noexcept { return N; }

    // Whether something did not fit since the last clear() or assignment.
    [[nodiscard]] bool truncated() const noexcept { return truncated_; }

    // --- Modifiers ------------------------------------------------------------------------

    void clear() noexcept {
        truncated_ = false;
        set_size(0);
    }

    FixedString& assign(std::string_view text) noexcept {
        truncated_ = false;
        if (text.size() <= N) {
            detail::copy_text(text_.data(), text.data(), text.size());
            set_size(text.size());
        } else { // too long to be a part of this string
            size_ = 0;
            // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): longer than the room left
            append_and_cut(text.data());
        }
        return *this;
    }

    FixedString& append(std::string_view text) noexcept {
        if (truncated_) {
            return *this;
        }
        const size_type old_size = size();
        if (text.size() <= N - old_size) {
            detail::copy_text(text_.data() + old_size, text.data(), text.size());
            set_size(old_size + text.size());
        } else {
            // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): longer than the room left
            append_and_cut(text.data());
        }
        return *this;
    }

    void push_back(char c) noexcept {
        if (truncated_) {
            return;
        }
        const size_type old_size = size();
        text_[old_size] = c; // in place of the terminator, for which there is always room
        if (old_size < N) {
            set_size(old_size + 1);
        } else {
            cut();
        }
    }

    // Formats straight into this string (std::format syntax). An argument may view this string,
    // but not through its c_str(): the terminator is the first character to be overwritten.
    template <class... Args>
    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): make_format_args takes lvalues
    FixedString& append_format(std::format_string<Args...> format, Args&&... args) {
        append_vformat(format.get(), std::make_format_args(args...));
        return *this;
    }

    DEGITX_NOINLINE void append_vformat(std::string_view format, std::format_args args) {
        if (truncated_) {
            return;
        }
        const size_type old_size = size();
        // If a formatter throws, the string is what it was: only the terminator needs repair.
        auto restore = ScopeExit{[this, old_size]() noexcept { set_size(old_size); }};
        // One character more than fits, for cut().
        detail::CountingOutput::Target room{.position = text_.data() + old_size,
                                            .end = text_.data() + N + 1};
        std::vformat_to(detail::CountingOutput(room), format, args);
        restore.release();
        if (room.total <= N - old_size) {
            set_size(old_size + room.total);
        } else {
            cut();
        }
    }

    void pop_back() noexcept {
        DEGITX_ASSERT(!empty());
        set_size(size() - 1);
    }

    FixedString& operator+=(std::string_view text) noexcept { return append(text); }
    FixedString& operator+=(char c) noexcept {
        push_back(c);
        return *this;
    }

    // --- Comparison -----------------------------------------------------------------------

    template <detail::StringViewLike Text>
    [[nodiscard]] friend bool operator==(const FixedString& a, const Text& b) noexcept {
        return a.view() == static_cast<std::string_view>(b);
    }
    template <detail::StringViewLike Text>
    [[nodiscard]] friend std::strong_ordering operator<=>(const FixedString& a,
                                                          const Text& b) noexcept {
        return a.view() <=> static_cast<std::string_view>(b);
    }

private:
    // One byte keeps short strings small. 16 bits for those between would save nothing that matters
    // and are as slow as 8 to read back right after they were written: push_back() takes 1.3 ns
    // with either and 0.8 with 32 bits (ADR 0030).
    using Size = std::conditional_t<(N <= 0xff), std::uint8_t, std::uint32_t>;

    void set_size(size_type count) noexcept {
        size_ = static_cast<Size>(count);
        text_[count] = '\0';
    }

    // `text` is longer than the room that is left. A pointer and not a std::string_view, which MSVC
    // passes in memory.
    DEGITX_NOINLINE void append_and_cut(const char* text) noexcept {
        const size_type old_size = size();
        std::memcpy(text_.data() + old_size, text, N + 1 - old_size);
        cut();
    }

    // All N + 1 characters are written, the last one being the first that does not fit: it tells
    // whether the cut goes through a UTF-8 sequence.
    void cut() noexcept {
        truncated_ = true;
        set_size(utf8_truncate({text_.data(), N + 1}, N).size());
    }

    Size size_ = 0;
    bool truncated_ = false;
    std::array<char, N + 1> text_; // indeterminate behind the terminator
};

static_assert(sizeof(FixedString<61>) == 64);

// Equal text hashes equally, whatever type holds it.
template <std::size_t N>
struct Hash<FixedString<N>> : Hash<std::string_view> {};

} // namespace degitx

template <std::size_t N>
// NOLINTNEXTLINE(cert-dcl58-cpp): specializing for a type of our own is allowed
struct std::formatter<degitx::FixedString<N>> : std::formatter<std::string_view> {
    template <class Context>
    auto format(const degitx::FixedString<N>& text, Context& context) const {
        return std::formatter<std::string_view>::format(text.view(), context);
    }
};
