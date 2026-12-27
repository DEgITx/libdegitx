#include <degitx/core/arena.hpp>
#include <degitx/core/hash_map.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/random.hpp>
#include <degitx/core/string.hpp>

#include <gtest/gtest.h>
#include <support/counting_resource.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace degitx::test {
struct ThrowsAfterOutput {};
} // namespace degitx::test

template <>
struct std::formatter<degitx::test::ThrowsAfterOutput> : std::formatter<std::string_view> {
    template <class Context>
    auto format(const degitx::test::ThrowsAfterOutput& /*value*/, Context& /*context*/) const
        -> Context::iterator {
        throw std::runtime_error("formatter");
    }
};

namespace degitx {
namespace {

using ArenaString = BasicString<PmrAllocator<char>>;
using test::CountingResource;
using test::ThrowsAfterOutput;

static_assert(sizeof(String) == 24);
static_assert(sizeof(ArenaString) == 32);
static_assert(std::is_nothrow_move_constructible_v<String>);
static_assert(std::is_nothrow_move_assignable_v<String>);
static_assert(std::is_copy_constructible_v<String> && std::is_copy_assignable_v<String>);
// A copy of an arena string would live in the same arena: only on request.
static_assert(!std::is_copy_constructible_v<ArenaString> &&
              !std::is_copy_assignable_v<ArenaString>);
static_assert(std::is_nothrow_move_constructible_v<ArenaString>);
static_assert(std::is_convertible_v<const char*, String>);
static_assert(!std::is_convertible_v<std::string_view, String> &&
              std::is_constructible_v<String, std::string_view>);
static_assert(!std::is_convertible_v<std::string, String> &&
              std::is_constructible_v<String, std::string>);
static_assert(!std::is_constructible_v<String, std::nullptr_t>);
static_assert(std::is_convertible_v<const String&, std::string_view>);

std::string letters(std::size_t count) {
    std::string text;
    for (std::size_t i = 0; i < count; ++i) {
        text.push_back(static_cast<char>('a' + (i * 7 + count) % 26));
    }
    return text;
}

// The text, the size and the terminator.
template <class Alloc>
void expect_text(const BasicString<Alloc>& actual, std::string_view expected) {
    ASSERT_EQ(actual.view(), expected);
    ASSERT_EQ(actual.size(), expected.size());
    ASSERT_EQ(actual.empty(), expected.empty());
    ASSERT_EQ(actual.data(), actual.c_str());
    ASSERT_EQ(actual.c_str()[expected.size()], '\0');
    ASSERT_GE(actual.capacity(), actual.size());
}

TEST(StringTest, StartsEmpty) {
    const String text;
    expect_text(text, "");
    EXPECT_TRUE(text.is_inline());
    EXPECT_EQ(text.capacity(), 23U);
    EXPECT_EQ(String::inline_capacity(), 23U);
    expect_text(String(""), "");
    expect_text(String(std::string_view{}), ""); // null data()
}

TEST(StringTest, EveryLengthAroundTheInlineBuffer) {
    for (std::size_t length = 0; length <= 70; ++length) {
        SCOPED_TRACE(length);
        const std::string expected = letters(length);
        const String text(expected);
        expect_text(text, expected);
        EXPECT_EQ(text.is_inline(), length <= 23);

        const String copy(text); // NOLINT(performance-unnecessary-copy-initialization)
        expect_text(copy, expected);
        expect_text(text.clone(), expected);
        String assigned = "something else that is longer than the inline buffer";
        assigned = text;
        expect_text(assigned, expected);
        String source(expected);
        const String moved(std::move(source));
        expect_text(moved, expected);
        expect_text(source, ""); // NOLINT(bugprone-use-after-move): a moved-from string is empty
        EXPECT_TRUE(source.is_inline());

        String pushed;
        for (const char c : expected) {
            pushed.push_back(c);
        }
        expect_text(pushed, expected);
    }
}

TEST(StringTest, KeepsNulsInside) {
    const std::string_view raw("a\0b\0", 4);
    String text(raw);
    expect_text(text, raw);
    text += raw;
    EXPECT_EQ(text.size(), 8U);
    EXPECT_NE(text, "a");
}

TEST(StringTest, HighBytesAreNotTheTag) {
    // The last inline byte is the tag; a character with its high bit set must not get there.
    const std::string expected(23, '\xff');
    String text(expected);
    expect_text(text, expected);
    EXPECT_TRUE(text.is_inline());
    text.pop_back();
    expect_text(text, std::string_view(expected).substr(1));
    text.push_back('\x80');
    text.push_back('\x80');
    EXPECT_FALSE(text.is_inline());
    expect_text(text, std::string(22, '\xff') + "\x80\x80");
}

TEST(StringTest, AssignsFromEverythingTextual) {
    String text = "literal";
    text = "another";
    expect_text(text, "another");
    text = std::string_view("view");
    expect_text(text, "view");
    text = std::string("string");
    expect_text(text, "string");
    const char* const pointer = "pointer";
    text = pointer;
    expect_text(text, "pointer");
    text = {};
    expect_text(text, "");
}

TEST(StringTest, ArgumentsMayBePartsOfTheString) {
    // Regression (dx String): appending a string to itself read freed memory, and assigning a part
    // of it to itself corrupted the first character.
    for (const std::size_t length : {5U, 11U, 12U, 23U, 24U, 31U, 100U}) {
        SCOPED_TRACE(length);
        const std::string base = letters(length);
        String text(base);
        text.append(text.view());
        expect_text(text, base + base);
        text = text.view().substr(0, length);
        expect_text(text, base);
        text = text.view().substr(2);
        expect_text(text, base.substr(2));
        text.assign(text);
        expect_text(text, base.substr(2));
        String& same = text;
        text = same;
        expect_text(text, base.substr(2));
        text = std::move(same);
        expect_text(text, base.substr(2));

        String full(base);
        while (full.size() < full.capacity()) {
            full.push_back('x');
        }
        const char first = full.front();
        full.push_back(full.front()); // grows while the argument is inside
        EXPECT_EQ(full.back(), first);

        String formatted(base);
        formatted.append_format("[{}]", formatted.view());
        expect_text(formatted, base + "[" + base + "]");
    }
}

TEST(StringTest, DoesNotAllocateWithoutGrowth) {
    CountingResource resource;
    {
        ArenaString text(&resource);
        text = "twenty three characters";
        text += "";
        EXPECT_EQ(resource.allocations, 0);

        text.reserve(100);
        EXPECT_EQ(resource.allocations, 1);
        for (int i = 0; i < 50; ++i) {
            text.assign("a new caption for every frame, ");
            text.append("made of several parts, ");
            text.append_format("with a number {:>8.2f}", i * 1.5);
            text.push_back('!');
            text.resize(100, '.');
            text.clear();
            text = "short"; // stays in the block
        }
        EXPECT_FALSE(text.is_inline());
        EXPECT_EQ(resource.allocations, 1);

        // An inline string moved in does not cost the block.
        ArenaString shorter("abc", &resource);
        text = std::move(shorter);
        EXPECT_FALSE(text.is_inline());
        expect_text(text, "abc");
        expect_text(shorter, ""); // NOLINT(bugprone-use-after-move)
        EXPECT_EQ(resource.allocations, 1);

        text.shrink_to_fit();
        EXPECT_TRUE(text.is_inline());
        expect_text(text, "abc");
        EXPECT_EQ(resource.bytes, 0);
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST(StringTest, ShrinkToFitKeepsALongText) {
    CountingResource resource;
    ArenaString text(letters(40), &resource);
    text.reserve(1000);
    const auto before = resource.bytes;
    text.shrink_to_fit();
    expect_text(text, letters(40));
    EXPECT_LT(resource.bytes, before);
    const int allocations = resource.allocations;
    text.shrink_to_fit(); // nothing left to give back
    EXPECT_EQ(resource.allocations, allocations);
}

// Characters and pieces take turns, inline, over the border to the heap and in a block.
TEST(StringTest, BuiltFromCharactersAndPieces) {
    for (std::size_t length = 0; length <= 40; ++length) {
        String text;
        std::string expected;
        for (int i = 0; i < 12; ++i) {
            text.append(letters(length % 7));
            expected += letters(length % 7);
            text.push_back(static_cast<char>('0' + i % 10));
            expected.push_back(static_cast<char>('0' + i % 10));
            expect_text(text, expected);
            text.append(letters(length));
            expected += letters(length);
            expect_text(text, expected);
            text.pop_back();
            expected.pop_back();
            text.push_back(text.empty() ? '-' : text.front());
            expected.push_back(expected.empty() ? '-' : expected.front());
            expect_text(text, expected);
        }
    }
}

TEST(StringTest, ModifiersReturnTheString) {
    String text;
    EXPECT_EQ(&text.append("a"), &text);
    EXPECT_EQ(&text.append(std::string(40, 'b')), &text);
    EXPECT_EQ(&text.append("c"), &text);
    EXPECT_EQ(&text.assign("d"), &text);
    EXPECT_EQ(&(text += "e"), &text);
    EXPECT_EQ(&text.append_format("{}", 1), &text);
    EXPECT_EQ(text, "de1");
    EXPECT_EQ(String().append("mesh_").append_format("{}", 42).append("/lod"), "mesh_42/lod");
}

TEST(StringTest, GrowsGeometrically) {
    CountingResource resource;
    ArenaString text(&resource);
    std::string expected;
    for (int i = 0; i < 10000; ++i) {
        const char c = static_cast<char>('a' + i % 26);
        text.push_back(c);
        expected.push_back(c);
    }
    expect_text(text, expected);
    EXPECT_LE(resource.allocations, 10);
}

TEST(StringTest, MovesTakeTheAllocatorAlong) {
    CountingResource first;
    CountingResource second;
    {
        ArenaString a(letters(50), &first);
        ArenaString b(letters(60), &second);
        const char* const data = b.data();
        a = std::move(b);
        EXPECT_EQ(a.data(), data);
        EXPECT_EQ(a.get_allocator().resource(), &second);
        EXPECT_EQ(first.bytes, 0);
        expect_text(a, letters(60));

        // An inline string from another resource: the block of the first one goes back to it.
        ArenaString c("inline", &first);
        a = std::move(c);
        EXPECT_EQ(a.get_allocator().resource(), &first);
        EXPECT_EQ(second.bytes, 0);
        expect_text(a, "inline");

        ArenaString d(letters(30), &second);
        swap(a, d);
        expect_text(a, letters(30));
        expect_text(d, "inline");
        EXPECT_EQ(a.get_allocator().resource(), &second);

        const ArenaString e = a.clone(&first);
        expect_text(e, letters(30));
        EXPECT_GT(first.bytes, 0);
    }
    EXPECT_EQ(first.bytes, 0);
    EXPECT_EQ(second.bytes, 0);
}

TEST(StringTest, ResizeFillsAndCuts) {
    String text = "abc";
    text.resize(5, '-');
    expect_text(text, "abc--");
    text.resize(2);
    expect_text(text, "ab");
    text.resize(40, '\xe9');
    expect_text(text, "ab" + std::string(38, '\xe9'));
    text.resize(3);
    expect_text(text, "ab\xe9");
    text.resize(0);
    expect_text(text, "");
}

TEST(StringTest, Compares) {
    const String a = "abc";
    const String b = "abd";
    const ArenaString c("abc");
    EXPECT_TRUE(a == a);
    EXPECT_TRUE(a != b);
    EXPECT_TRUE(a == c);
    EXPECT_TRUE(c == a);
    EXPECT_TRUE(a == "abc");
    EXPECT_TRUE("abc" == a);
    EXPECT_TRUE(a == std::string_view("abc"));
    EXPECT_TRUE(std::string_view("abc") == a);
    EXPECT_TRUE(a == std::string("abc"));
    EXPECT_TRUE(String() == std::string_view{}); // null data()
    EXPECT_FALSE(a == std::string_view{});
    EXPECT_TRUE(a < b);
    EXPECT_TRUE(b > "abc");
    EXPECT_TRUE("abb" < a);
    EXPECT_TRUE((a <=> b) == std::strong_ordering::less);
    // Bytes compare as unsigned, like in std::string.
    EXPECT_TRUE(String("\x7f") < String("\x80"));
}

TEST(StringTest, IsAHashKeyFoundByView) {
    HashMap<String, int> map;
    map.try_emplace("short", 1);
    map.try_emplace(String("a key that does not fit into the object"), 2);
    EXPECT_EQ(map.find(std::string_view("short"))->second, 1);
    EXPECT_EQ(map.find("a key that does not fit into the object")->second, 2);
    EXPECT_EQ(map.find(String("short"))->second, 1);
    EXPECT_EQ(map.find("missing"), map.end());
    EXPECT_EQ(Hash<String>{}(String("abc")), Hash<std::string_view>{}("abc"));
}

TEST(StringTest, IsFormattedAsText) {
    const String text = "abc";
    EXPECT_EQ(std::format("{}|{:>5}|{:.2}", text, text, text), "abc|  abc|ab");
}

TEST(StringTest, FormatsInPlace) {
    for (std::size_t length = 0; length < 60; ++length) {
        SCOPED_TRACE(length);
        String text = "x=";
        const std::string argument = letters(length);
        text.append_format("{}, {}", argument, 42);
        expect_text(text, "x=" + argument + ", 42");
    }
    String empty;
    empty.append_format("");
    expect_text(empty, "");
    String long_text;
    long_text.append_format("{:>5000}", 7); // longer than the buffers of the formatter
    expect_text(long_text, std::string(4999, ' ') + "7");
}

TEST(StringTest, IsIntactAfterAFormatterThrows) {
    for (const std::size_t length : {3U, 23U, 60U}) {
        String text(letters(length));
        EXPECT_THROW(text.append_format("written first {}", ThrowsAfterOutput{}),
                     std::runtime_error);
        expect_text(text, letters(length));
    }
}

// The same operations on a std::string, thousands of times, with arguments that are often a part
// of the string.
TEST(StringTest, BehavesLikeStdString) {
    CountingResource resource;
    {
        Xoshiro256PlusPlus rng(15);
        ArenaString text(&resource);
        std::string model;
        const auto pick = [&rng](std::size_t limit) {
            return static_cast<std::size_t>(uniform_below(rng, limit + 1));
        };
        for (int step = 0; step < 50000; ++step) {
            const std::size_t begin = pick(model.size());
            const std::size_t count = pick(model.size() - begin);
            switch (pick(11)) {
            case 0:
                text.append(text.view().substr(begin, count));
                model.append(std::string(model, begin, count));
                break;
            case 1:
                text = text.view().substr(begin, count);
                model = std::string(model, begin, count);
                break;
            case 2: {
                const std::string other = letters(pick(40));
                text.append(other);
                model.append(other);
                break;
            }
            case 3: {
                const std::string other = letters(pick(40));
                text = other;
                model = other;
                break;
            }
            case 4:
            case 5:
                text.push_back('q');
                model.push_back('q');
                break;
            case 6:
                if (!model.empty()) {
                    text.pop_back();
                    model.pop_back();
                }
                break;
            case 7: {
                const std::size_t size = pick(60);
                text.resize(size, 'r');
                model.resize(size, 'r');
                break;
            }
            case 8:
                text.shrink_to_fit();
                break;
            case 9: {
                ArenaString other = text.clone();
                other.push_back('m');
                text = std::move(other);
                model.push_back('m');
                break;
            }
            case 10:
                text.append_format("{}", text.view().substr(begin, count));
                model.append(std::string(model, begin, count));
                break;
            default:
                text.reserve(pick(200));
                break;
            }
            if (model.size() > 400) {
                text.clear();
                model.clear();
            }
            expect_text(text, model);
            if (HasFatalFailure()) {
                FAIL() << "step " << step;
            }
        }
    }
    EXPECT_EQ(resource.bytes, 0);
}

TEST(StringTest, LivesInAnArena) {
    MonotonicArena arena;
    const ArenaScope scope(arena);
    ArenaString path(&arena);
    path.append("a path that is put together ");
    path.append("in the memory of an arena");
    EXPECT_EQ(path, "a path that is put together in the memory of an arena");
    EXPECT_GT(arena.used(), 0U);
}

TEST(StringDeathTest, ChecksItsLimits) {
    String text = "abc";
    EXPECT_DEATH_IF_SUPPORTED(text.reserve(SIZE_MAX), "max_size");
#if DEGITX_ASSERTS_ENABLED
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(text[3]), "index");
    text.clear();
    EXPECT_DEATH_IF_SUPPORTED(text.pop_back(), "empty");
#endif
}

} // namespace
} // namespace degitx
