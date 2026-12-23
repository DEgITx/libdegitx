#include <degitx/core/fixed_string.hpp>
#include <degitx/core/hash_map.hpp>
#include <degitx/core/random.hpp>
#include <degitx/core/string.hpp>
#include <degitx/core/utf8.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace degitx::test {
struct WritesThenThrows {};
} // namespace degitx::test

template <>
struct std::formatter<degitx::test::WritesThenThrows> : std::formatter<std::string_view> {
    template <class Context>
    auto format(const degitx::test::WritesThenThrows& /*value*/, Context& context) const
        -> Context::iterator {
        std::formatter<std::string_view>::format("0123456789", context);
        throw std::runtime_error("formatter");
    }
};

namespace degitx {
namespace {

static_assert(std::is_trivially_copyable_v<FixedString<15>>);
static_assert(sizeof(FixedString<253>) == 256);
static_assert(sizeof(FixedString<255>) == 258);
static_assert(sizeof(FixedString<256>) == 264); // four bytes for the size
static_assert(std::is_convertible_v<const char*, FixedString<15>>);
static_assert(!std::is_convertible_v<std::string_view, FixedString<15>> &&
              std::is_constructible_v<FixedString<15>, std::string_view>);
static_assert(std::is_constructible_v<FixedString<15>, std::string>);
static_assert(!std::is_constructible_v<FixedString<15>, std::nullptr_t>);
static_assert(std::is_convertible_v<const FixedString<15>&, std::string_view>);

template <std::size_t N>
void expect_text(const FixedString<N>& actual, std::string_view expected, bool truncated) {
    ASSERT_EQ(actual.view(), expected);
    ASSERT_EQ(actual.size(), expected.size());
    ASSERT_EQ(actual.empty(), expected.empty());
    ASSERT_EQ(actual.c_str()[expected.size()], '\0');
    ASSERT_EQ(actual.truncated(), truncated);
}

TEST(FixedStringTest, HoldsExactlyItsCapacity) {
    FixedString<4> text;
    expect_text(text, "", false);
    EXPECT_EQ(text.capacity(), 4U);
    text = "abcd";
    expect_text(text, "abcd", false);
    text = "abcde";
    expect_text(text, "abcd", true);
    text = std::string("xy");
    expect_text(text, "xy", false);
    text = {};
    expect_text(text, "", false);
    expect_text(FixedString<4>("abcdef"), "abcd", true);
    expect_text(FixedString<4>(std::string_view()), "", false);
}

TEST(FixedStringTest, BuildsText) {
    FixedString<31> text = "a";
    text.append("bc").append("").append_format("{}-{:.1f}", 7, 2.5).append("!");
    text += "de";
    text += 'f';
    text.push_back('g');
    expect_text(text, "abc7-2.5!defg", false);
    text.pop_back();
    EXPECT_EQ(text.front(), 'a');
    EXPECT_EQ(text.back(), 'f');
    text[1] = 'B';
    std::string copy(text.begin(), text.end());
    EXPECT_EQ(copy, "aBc7-2.5!def");
    text.clear();
    expect_text(text, "", false);
}

TEST(FixedStringTest, NothingFollowsACut) {
    // Otherwise the text would have a hole: "abcd" + "ef" + "g" must not give "abcdg".
    FixedString<5> text = "abcd";
    text.append("\xd0\x96"); // one character of two bytes, room for one byte
    expect_text(text, "abcd", true);
    text.append("g");
    text.push_back('g');
    text.append_format("{}", 1);
    expect_text(text, "abcd", true);
    text.assign("g");
    expect_text(text, "g", false);
    text.append("123456");
    expect_text(text, "g1234", true);
    text.clear();
    text.push_back('h');
    expect_text(text, "h", false);
}

TEST(FixedStringTest, NeverSplitsAUtf8Sequence) {
    // 1, 2, 3 and 4 bytes; in every position relative to the end, by every way in.
    const std::string source = "a\xd0\x96\xe2\x82\xac\xf0\x9f\x98\x80";
    for (std::size_t shift = 0; shift <= 12; ++shift) {
        const std::string full = std::string(shift, '.') + source;
        const std::string_view expected = utf8_truncate(full, 11);
        ASSERT_TRUE(utf8_is_valid(expected));
        const bool cut = full.size() > 11;
        FixedString<11> whole(full);
        expect_text(whole, expected, cut);
        FixedString<11> bytes;
        FixedString<11> appended;
        for (const char c : full) {
            bytes.push_back(c);
            appended.append(std::string_view(&c, 1));
        }
        expect_text(bytes, expected, cut);
        expect_text(appended, expected, cut);
        FixedString<11> formatted;
        formatted.append_format("{}", full);
        expect_text(formatted, expected, cut);
    }
}

TEST(FixedStringTest, AgreesWithAnUnlimitedString) {
    // Any bytes, valid UTF-8 or not: always the prefix that utf8_truncate() gives.
    Xoshiro256PlusPlus rng(11);
    for (int round = 0; round < 3000; ++round) {
        FixedString<40> text;
        std::string full;
        for (int step = 0; step < 12; ++step) {
            std::string piece;
            const auto length = uniform_below(rng, 14);
            for (std::uint64_t i = 0; i < length; ++i) {
                piece.push_back(static_cast<char>(uniform_below(rng, 256)));
            }
            switch (uniform_below(rng, 3)) {
            case 0:
                text.append(piece);
                break;
            case 1:
                text.append_format("{}", std::string_view(piece));
                break;
            default:
                std::ranges::for_each(piece, [&](char c) { text.push_back(c); });
                break;
            }
            full += piece;
            ASSERT_NO_FATAL_FAILURE(expect_text(text, utf8_truncate(full, 40), full.size() > 40));
        }
    }
}

TEST(FixedStringTest, ArgumentsMayBePartsOfItself) {
    FixedString<20> text = "0123456789";
    text.append(text);
    expect_text(text, "01234567890123456789", false);
    text = text.view().substr(3, 9);
    expect_text(text, "345678901", false);
    text.append_format("[{}]", text.view().substr(1, 3));
    expect_text(text, "345678901[456]", false);
    text.append(text.view());
    expect_text(text, "345678901[456]345678", true);
}

TEST(FixedStringTest, AThrowingFormatterChangesNothing) {
    for (const std::string_view old : {"ab", "abcdefghijkl"}) { // the output fits or does not
        FixedString<16> text(old);
        EXPECT_THROW(text.append_format("{}", test::WritesThenThrows{}), std::runtime_error);
        expect_text(text, old, false);
    }
}

TEST(FixedStringTest, LargeSizes) {
    const std::string long_text(70000, 'x');
    FixedString<255> bytes(long_text);
    EXPECT_EQ(bytes.size(), 255U);
    FixedString<256> two(long_text);
    EXPECT_EQ(two.size(), 256U);
    FixedString<65535> words(long_text);
    EXPECT_EQ(words.size(), 65535U);
    FixedString<65536> four(long_text);
    EXPECT_EQ(four.size(), 65536U);
    EXPECT_TRUE(bytes.truncated() && two.truncated() && words.truncated() && four.truncated());
    EXPECT_EQ(four.view(), std::string_view(long_text).substr(0, 65536));
}

TEST(FixedStringTest, ComparesHashesAndFormatsAsText) {
    const FixedString<7> a = "mesh";
    const FixedString<30> b = "mesh";
    EXPECT_TRUE(a == b);
    EXPECT_TRUE(b == a);
    EXPECT_TRUE(a == "mesh" && "mesh" == a);
    EXPECT_TRUE(a == std::string("mesh") && std::string_view("mesh") == a);
    EXPECT_TRUE(a == String("mesh") && String("mesh") == a);
    EXPECT_TRUE(a != FixedString<7>("mesa"));
    EXPECT_TRUE(a < FixedString<7>("mesi") && a > "mes");
    EXPECT_TRUE((a <=> b) == std::strong_ordering::equal);
    EXPECT_EQ(FixedString<4>("meshes"), a); // the flag is no part of the value
    EXPECT_EQ(std::format("{:>6}", a), "  mesh");

    HashMap<FixedString<15>, int> ids;
    ids["albedo"] = 1;
    ids["normal"] = 2;
    EXPECT_EQ(*ids.get(std::string_view("normal")), 2);
    EXPECT_FALSE(ids.contains("depth"));
}

TEST(FixedStringTest, CopiesKeepTheFlag) {
    const FixedString<3> cut("abcd");
    const FixedString<3> copy = cut; // NOLINT(performance-unnecessary-copy-initialization)
    expect_text(copy, "abc", true);
    FixedString<3> other = "x";
    other = copy;
    expect_text(other, "abc", true);
    other = FixedString<8>("yz"); // another type: text, like any other
    expect_text(other, "yz", false);
}

} // namespace
} // namespace degitx
