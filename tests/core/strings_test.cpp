#include <degitx/core/strings.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace degitx {
namespace {

using namespace std::string_view_literals;

static_assert(trim("  \t value \r\n") == "value");
static_assert(trim_left("  a b  ") == "a b  ");
static_assert(trim_right("  a b  ") == "  a b");
static_assert(trim(" \t\n").empty());
static_assert(trim("").empty());

static_assert(std::ranges::forward_range<SplitView<char>>);
static_assert(std::ranges::view<SplitView<std::string_view>>);
static_assert(std::ranges::borrowed_range<SplitView<char>>);
static_assert(std::forward_iterator<SplitView<char>::Iterator>);
static_assert(std::ranges::distance(split("a,b,,c", ',')) == 4);
static_assert(*split("key=value", '=').begin() == "key");

template <class Range>
std::vector<std::string_view> collect(Range&& range) {
    std::vector<std::string_view> result;
    std::ranges::copy(range, std::back_inserter(result));
    return result;
}

using Fields = std::vector<std::string_view>;

TEST(StringsTest, TrimKeepsInnerWhitespaceAndNonAscii) {
    EXPECT_EQ(trim("\v\f a \t b \f\v"), "a \t b");
    // U+00A0 (C2 A0) is not ASCII whitespace.
    EXPECT_EQ(trim("\xC2\xA0x\xC2\xA0"), "\xC2\xA0x\xC2\xA0");
}

TEST(StringsTest, SplitKeepsEmptyFields) {
    EXPECT_EQ(collect(split("a,b,c", ',')), (Fields{"a", "b", "c"}));
    EXPECT_EQ(collect(split("a,,b", ',')), (Fields{"a", "", "b"}));
    EXPECT_EQ(collect(split(",a,", ',')), (Fields{"", "a", ""}));
    EXPECT_EQ(collect(split("", ',')), (Fields{""}));
    EXPECT_EQ(collect(split(",", ',')), (Fields{"", ""}));
    EXPECT_EQ(collect(split("abc", ',')), (Fields{"abc"}));
}

TEST(StringsTest, SplitByStringDelimiter) {
    EXPECT_EQ(collect(split("a\r\nb\r\n\r\nc", "\r\n"sv)), (Fields{"a", "b", "", "c"}));
    EXPECT_EQ(collect(split("a::b:c", "::"sv)), (Fields{"a", "b:c"}));
    EXPECT_EQ(collect(split("::", "::"sv)), (Fields{"", ""}));
    EXPECT_EQ(collect(split("", "::"sv)), (Fields{""}));
    // Non-overlapping, left to right.
    EXPECT_EQ(collect(split("aaa", "aa"sv)), (Fields{"", "a"}));
}

TEST(StringsTest, SplitFieldsAreViewsIntoTheText) {
    const std::string text = "x;y";
    const auto fields = collect(split(text, ';'));
    ASSERT_EQ(fields.size(), 2U);
    EXPECT_EQ(fields[0].data(), text.data());
    EXPECT_EQ(fields[1].data(), text.data() + 2);
}

TEST(StringsTest, SplitIteratorsAreMultiPass) {
    const auto view = split("a,,b", ',');
    auto first = view.begin();
    auto copy = first;
    ++first;
    EXPECT_EQ(*copy, "a");
    EXPECT_EQ(*first, "");
    EXPECT_NE(first, copy);
    ++copy;
    EXPECT_EQ(first, copy);
    // Equal empty fields at different positions are different iterators.
    const auto empties = split(",", ',');
    auto a = empties.begin();
    auto b = std::next(a);
    EXPECT_EQ(*a, "");
    EXPECT_EQ(*b, "");
    EXPECT_NE(a, b);
    EXPECT_EQ(std::next(b), empties.end());
}

TEST(StringsTest, SplitComposesWithRangeAdaptors) {
    auto non_empty = split(" a , ,b,", ',') | std::views::transform(trim) |
                     std::views::filter([](std::string_view f) { return !f.empty(); });
    EXPECT_EQ(collect(non_empty), (Fields{"a", "b"}));
}

TEST(StringsTest, Contains) {
    static_assert(contains("GET /weather", "/we") && !contains("GET /weather", "POST"));
    static_assert(contains("a=b", '=') && !contains("a=b", ';'));
    EXPECT_TRUE(contains("abc", "abc"));
    EXPECT_FALSE(contains("abc", "abcd"));
    EXPECT_TRUE(contains("abc", ""));
    EXPECT_TRUE(contains("", ""));
    EXPECT_FALSE(contains("", 'a'));
    EXPECT_TRUE(contains("a\0b"sv, '\0'));
}

TEST(StringsTest, SplitOnce) {
    const auto pair = split_once("key=value=x", '=');
    ASSERT_TRUE(pair.has_value());
    EXPECT_EQ(pair->first, "key");
    EXPECT_EQ(pair->second, "value=x");
    EXPECT_FALSE(split_once("novalue", '=').has_value());

    const auto [name, rest] = split_once("Host: example.org", ": "sv).value();
    EXPECT_EQ(name, "Host");
    EXPECT_EQ(rest, "example.org");
    const auto empty = split_once("=", '=');
    ASSERT_TRUE(empty.has_value());
    EXPECT_TRUE(empty->first.empty() && empty->second.empty());
}

TEST(StringsDeathTest, EmptyDelimiterIsRejected) {
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(split("abc", ""sv)), "empty delimiter");
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(split_once("abc", ""sv)), "empty delimiter");
}

} // namespace
} // namespace degitx
