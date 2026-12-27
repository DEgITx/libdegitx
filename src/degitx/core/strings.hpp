#pragma once

// Allocation-free string helpers over std::string_view.
//
//   contains(text, needle)          std::string_view::contains(), which C++20 does not have yet
//   trim / trim_left / trim_right   strip ASCII whitespace (ascii_is_space)
//   split(text, delimiter)          lazy forward range of the fields between delimiters
//   split_once(text, delimiter)     the parts before and after the first delimiter
//
// Results are views into the input: they are valid as long as the input text is. A delimiter is
// a char or a non-empty std::string_view (matched as a whole, not as a set of characters).

#include <degitx/core/ascii.hpp>
#include <degitx/core/assert.hpp>

#include <concepts>
#include <cstddef>
#include <iterator>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>

namespace degitx {

// Whether `needle` occurs in `text`. An empty one occurs in every text.
[[nodiscard]] constexpr bool contains(std::string_view text, std::string_view needle) noexcept {
    return text.find(needle) != std::string_view::npos;
}
[[nodiscard]] constexpr bool contains(std::string_view text, char needle) noexcept {
    return text.find(needle) != std::string_view::npos;
}

[[nodiscard]] constexpr std::string_view trim_left(std::string_view text) noexcept {
    std::size_t begin = 0;
    while (begin < text.size() && ascii_is_space(text[begin])) {
        ++begin;
    }
    return text.substr(begin);
}

[[nodiscard]] constexpr std::string_view trim_right(std::string_view text) noexcept {
    std::size_t end = text.size();
    while (end > 0 && ascii_is_space(text[end - 1])) {
        --end;
    }
    return text.substr(0, end);
}

[[nodiscard]] constexpr std::string_view trim(std::string_view text) noexcept {
    return trim_right(trim_left(text));
}

namespace detail {

template <class Delimiter>
concept SplitDelimiter = std::same_as<Delimiter, char> || std::same_as<Delimiter, std::string_view>;

template <SplitDelimiter Delimiter>
[[nodiscard]] constexpr std::size_t delimiter_size(Delimiter delimiter) noexcept {
    if constexpr (std::same_as<Delimiter, char>) {
        return 1;
    } else {
        return delimiter.size();
    }
}

} // namespace detail

// The fields of `text` separated by `delimiter`. n delimiters give exactly n + 1 fields, so
// empty fields are kept: "a,,b" -> {"a", "", "b"}, "" -> {""}, "a," -> {"a", ""}. Filter or trim
// the fields as the format requires. A borrowed view: iterators refer to the text, not to the
// SplitView, and stay valid as long as the text does.
template <detail::SplitDelimiter Delimiter>
class SplitView : public std::ranges::view_interface<SplitView<Delimiter>> {
public:
    class Iterator {
    public:
        using value_type = std::string_view;
        using difference_type = std::ptrdiff_t;
        using iterator_concept = std::forward_iterator_tag;
        using iterator_category = std::forward_iterator_tag;

        constexpr Iterator() noexcept = default;

        [[nodiscard]] constexpr std::string_view operator*() const noexcept {
            DEGITX_ASSERT(!done_);
            return field_;
        }

        constexpr Iterator& operator++() noexcept {
            DEGITX_ASSERT(!done_);
            advance();
            return *this;
        }

        constexpr Iterator operator++(int) noexcept {
            Iterator previous = *this;
            ++*this;
            return previous;
        }

        // Fields are distinct positions in one text, so the start of the field identifies the
        // iterator (even an empty field has a distinct start).
        [[nodiscard]] friend constexpr bool operator==(const Iterator& a,
                                                       const Iterator& b) noexcept {
            return a.done_ == b.done_ && (a.done_ || a.field_.data() == b.field_.data());
        }

        [[nodiscard]] friend constexpr bool operator==(const Iterator& iterator,
                                                       std::default_sentinel_t /*end*/) noexcept {
            return iterator.done_;
        }

    private:
        friend class SplitView;

        constexpr Iterator(std::string_view text, Delimiter delimiter) noexcept
            : rest_(text), delimiter_(delimiter), done_(false) {
            advance();
        }

        constexpr void advance() noexcept {
            if (!has_rest_) {
                done_ = true;
                field_ = {};
                return;
            }
            const std::size_t position = rest_.find(delimiter_);
            if (position == std::string_view::npos) {
                field_ = rest_;
                rest_ = rest_.substr(rest_.size());
                has_rest_ = false;
            } else {
                field_ = rest_.substr(0, position);
                rest_ = rest_.substr(position + detail::delimiter_size(delimiter_));
            }
        }

        std::string_view rest_;  // the text after the current field's delimiter
        std::string_view field_; // the current field
        Delimiter delimiter_{};
        bool has_rest_ = true; // a delimiter followed the current field: one more field follows
        bool done_ = true;
    };

    constexpr SplitView() noexcept = default;

    constexpr SplitView(std::string_view text, Delimiter delimiter) noexcept
        : text_(text), delimiter_(delimiter) {
        if constexpr (std::same_as<Delimiter, std::string_view>) {
            DEGITX_CHECK_MSG(!delimiter.empty(), "split: empty delimiter");
        }
    }

    [[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator(text_, delimiter_); }
    [[nodiscard]] constexpr std::default_sentinel_t end() const noexcept { return {}; }

private:
    std::string_view text_;
    Delimiter delimiter_{};
};

[[nodiscard]] constexpr SplitView<char> split(std::string_view text, char delimiter) noexcept {
    return {text, delimiter};
}

[[nodiscard]] constexpr SplitView<std::string_view> split(std::string_view text,
                                                          std::string_view delimiter) noexcept {
    return {text, delimiter};
}

// The parts before and after the first `delimiter`, or nullopt if there is none:
// split_once("key=value=x", '=') -> {"key", "value=x"}.
[[nodiscard]] constexpr std::optional<std::pair<std::string_view, std::string_view>>
split_once(std::string_view text, char delimiter) noexcept {
    const std::size_t position = text.find(delimiter);
    if (position == std::string_view::npos) {
        return std::nullopt;
    }
    return std::pair{text.substr(0, position), text.substr(position + 1)};
}

[[nodiscard]] constexpr std::optional<std::pair<std::string_view, std::string_view>>
split_once(std::string_view text, std::string_view delimiter) noexcept {
    DEGITX_CHECK_MSG(!delimiter.empty(), "split_once: empty delimiter");
    const std::size_t position = text.find(delimiter);
    if (position == std::string_view::npos) {
        return std::nullopt;
    }
    return std::pair{text.substr(0, position), text.substr(position + delimiter.size())};
}

} // namespace degitx

// A standard library customization point; its name is not ours to choose.
// NOLINTBEGIN(readability-identifier-naming)
template <degitx::detail::SplitDelimiter Delimiter>
inline constexpr bool std::ranges::enable_borrowed_range<degitx::SplitView<Delimiter>> = true;
// NOLINTEND(readability-identifier-naming)
