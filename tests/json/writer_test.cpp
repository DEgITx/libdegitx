#include <degitx/json/parse.hpp>
#include <degitx/json/writer.hpp>

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace degitx::json {
namespace {

using namespace std::string_literals;

std::string quoted(std::string_view text, const WriteOptions& options = {}) {
    std::string out;
    append_string(out, text, options);
    return out;
}

Value parsed(std::string_view text) {
    Result<Value> result = parse(text);
    EXPECT_TRUE(result) << result.error().message();
    return result ? std::move(*result) : Value{};
}

TEST(JsonWriterTest, Compact) {
    const Value doc = object({{"id", 42},
                              {"name", "x"},
                              {"tags", array({"a", 1, 2.5, true, nullptr})},
                              {"empty", object()},
                              {"none", array()}});
    EXPECT_EQ(write(doc),
              R"({"id":42,"name":"x","tags":["a",1,2.5,true,null],"empty":{},"none":[]})");
}

TEST(JsonWriterTest, Pretty) {
    const Value doc = parsed(R"({"a":1,"b":[1,{"c":[]},{}],"d":{"e":null}})");
    EXPECT_EQ(write(doc, {.indent = 2}), R"({
  "a": 1,
  "b": [
    1,
    {
      "c": []
    },
    {}
  ],
  "d": {
    "e": null
  }
})");
    EXPECT_EQ(write(Value(1), {.indent = 4}), "1");
    EXPECT_EQ(write(array(), {.indent = 4}), "[]");
}

TEST(JsonWriterTest, Streaming) {
    std::string out = "prefix:";
    Writer writer(out);
    EXPECT_FALSE(writer.complete());
    writer.begin_object();
    writer.key("n");
    writer.value(std::numeric_limits<std::int64_t>::min());
    writer.key("u");
    writer.value(std::numeric_limits<std::uint64_t>::max());
    writer.key("small");
    writer.value(std::uint8_t{200});
    writer.key("list");
    writer.begin_array();
    writer.value(std::string("s"));
    writer.null();
    writer.value(false);
    writer.value(parsed(R"({"k":[1]})"));
    writer.end_array();
    writer.end_object();
    EXPECT_TRUE(writer.complete());
    EXPECT_EQ(out, R"(prefix:{"n":-9223372036854775808,"u":18446744073709551615,"small":200,)"
                   R"("list":["s",null,false,{"k":[1]}]})");
}

TEST(JsonWriterTest, StdFormat) {
    const Value doc = object({{"a", array({1, "x"})}});
    EXPECT_EQ(std::format("reply: {}", doc), R"(reply: {"a":[1,"x"]})");
    EXPECT_EQ(std::format("[{:>6}]", Value(42)), "[    42]");
}

TEST(JsonWriterTest, Escaping) {
    EXPECT_EQ(quoted("plain"), R"("plain")");
    EXPECT_EQ(quoted("q\"b\\s/"), R"("q\"b\\s/")");
    EXPECT_EQ(quoted("\b\f\n\r\t"), R"("\b\f\n\r\t")");
    EXPECT_EQ(quoted("\x01\x1f\x7f"s), "\"\\u0001\\u001f\x7f\"");
    EXPECT_EQ(quoted("nul\0in"s), R"("nul\u0000in")");
    EXPECT_EQ(quoted("\xD0\x9F\xD1\x80\xD0\xB8 \xF0\x9F\x98\x80"),
              "\"\xD0\x9F\xD1\x80\xD0\xB8 \xF0\x9F\x98\x80\"");
    // Special bytes at every offset of a long string (the 8-byte scan).
    for (std::size_t at = 0; at < 20; ++at) {
        std::string text(20, 'x');
        text[at] = '"';
        std::string expected = "\"" + text.substr(0, at) + "\\\"" + text.substr(at + 1) + "\"";
        EXPECT_EQ(quoted(text), expected);
    }
}

TEST(JsonWriterTest, UnicodeEscapesAndInvalidUtf8) {
    const WriteOptions ascii{.escape_unicode = true};
    EXPECT_EQ(quoted("\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80", ascii),
              "\"\\u00e9 \\u20ac \\ud83d\\ude00\"");
    // Invalid UTF-8 becomes U+FFFD per maximal subpart: output is always valid.
    EXPECT_EQ(quoted("a\xC0\x80z"), "\"a\xEF\xBF\xBD\xEF\xBF\xBDz\"");
    EXPECT_EQ(quoted("a\xE2\x82z"), "\"a\xEF\xBF\xBDz\"");
    EXPECT_EQ(quoted("a\xFF", ascii), "\"a\\ufffd\"");
    // Without validation, bytes are copied as they are.
    EXPECT_EQ(quoted("a\xFFz", {.validate_utf8 = false}), "\"a\xFFz\"");
}

TEST(JsonWriterTest, Numbers) {
    EXPECT_EQ(write(Value(0.1)), "0.1");
    EXPECT_EQ(write(Value(1.0)), "1.0");
    EXPECT_EQ(write(Value(-0.0)), "-0.0");
    EXPECT_EQ(write(Value(1e21)), "1e+21");
    EXPECT_EQ(write(Value(123456789012.0)), "123456789012.0");
    EXPECT_EQ(write(Value(5e-324)), "5e-324");
    EXPECT_EQ(write(Value(std::nan(""))), "null");
    EXPECT_EQ(write(Value(-std::numeric_limits<double>::infinity())), "null");
    // Doubles survive a round trip bit for bit, and stay doubles.
    for (const double d : {0.1, 1.0 / 3.0, 1e300, -2.5e-300, 9007199254740993.0, 1.0}) {
        const Value back = parsed(write(Value(d)));
        EXPECT_EQ(back.kind(), Kind::float64);
        EXPECT_EQ(back.as_double(), d);
    }
}

TEST(JsonWriterTest, Floats) {
    const auto text = [](float number) {
        std::string out;
        Writer(out).value(number);
        return out;
    };
    EXPECT_EQ(text(0.1F), "0.1"); // the double nearest to it is 0.10000000149011612
    EXPECT_EQ(text(16.7F), "16.7");
    EXPECT_EQ(text(1.0F), "1.0");
    EXPECT_EQ(text(-0.0F), "-0.0");
    EXPECT_EQ(text(std::numeric_limits<float>::infinity()), "null");
    // Read back through a double, as every reader does. 0x15ae43fd is the only float whose
    // shortest text does not survive that; the test takes it, its neighbours and a sweep.
    const auto survives = [&](std::uint32_t bits) {
        const auto number = std::bit_cast<float>(bits);
        const Value back = parsed(text(number));
        EXPECT_EQ(std::bit_cast<std::uint32_t>(static_cast<float>(back.as_double())), bits)
            << text(number);
    };
    for (const std::uint32_t bits : {0x15AE43FCU, 0x15AE43FDU, 0x15AE43FEU, 0x95AE43FDU, 1U,
                                     0x007FFFFFU, 0x00800000U, 0x7F7FFFFFU}) {
        survives(bits);
    }
    for (std::uint32_t bits = 0; bits < 0x7F800000U; bits += 99'991) {
        survives(bits);
    }
}

TEST(JsonWriterTest, Integers) {
    // Digits are written eight at a time: every group boundary, the extremes, and a sweep of
    // magnitudes must match std::to_chars.
    const auto expected = [](auto number) {
        std::array<char, 24> buffer{};
        const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), number);
        return std::string(buffer.data(), result.ptr);
    };
    std::vector<std::int64_t> signed_numbers = {0, std::numeric_limits<std::int64_t>::max(),
                                                std::numeric_limits<std::int64_t>::min(),
                                                std::numeric_limits<std::int64_t>::min() + 1};
    std::vector<std::uint64_t> unsigned_numbers = {std::numeric_limits<std::uint64_t>::max(),
                                                   std::uint64_t{1} << 63U};
    std::uint64_t power = 1;
    for (int digits = 1; digits <= 19; ++digits) {
        power *= 10;
        for (const std::uint64_t near :
             {power - 1, power, power + 1, power / 2, power - power / 10}) {
            signed_numbers.push_back(static_cast<std::int64_t>(near));
            signed_numbers.push_back(-static_cast<std::int64_t>(near));
            unsigned_numbers.push_back(near);
        }
    }
    std::uint64_t x = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < 1000; ++i) {
        x ^= x << 13U;
        x ^= x >> 7U;
        x ^= x << 17U;
        unsigned_numbers.push_back(x >> (static_cast<unsigned>(i) % 64U));
        signed_numbers.push_back(static_cast<std::int64_t>(x) >> (static_cast<unsigned>(i) % 64U));
    }
    for (const std::int64_t number : signed_numbers) {
        EXPECT_EQ(write(Value(number)), expected(number));
    }
    for (const std::uint64_t number : unsigned_numbers) {
        EXPECT_EQ(write(Value(number)), expected(number));
    }
}

TEST(JsonWriterTest, RoundTrip) {
    const std::string_view text = R"({"a":[1,-2,3.5,"x\ny",true,false,null],)"
                                  R"("b":{"c":{"d":[]}},"e":18446744073709551615,"f":"\u00e9"})";
    const Value doc = parsed(text);
    EXPECT_EQ(parsed(write(doc)), doc);
    EXPECT_EQ(parsed(write(doc, {.indent = 3})), doc);
    EXPECT_EQ(parsed(write(doc, {.escape_unicode = true})), doc);
}

#if DEGITX_ASSERTS_ENABLED
TEST(JsonWriterDeathTest, Misuse) {
    std::string out;
    EXPECT_DEATH_IF_SUPPORTED(
        {
            Writer w(out);
            w.begin_object();
            w.value(1);
        },
        "needs a key first");
    EXPECT_DEATH_IF_SUPPORTED(
        {
            Writer w(out);
            w.begin_array();
            w.key("k");
        },
        "a key outside an object");
    EXPECT_DEATH_IF_SUPPORTED(
        {
            Writer w(out);
            w.begin_array();
            w.end_object();
        },
        "unbalanced");
    EXPECT_DEATH_IF_SUPPORTED(
        {
            Writer w(out);
            w.value(1);
            w.value(2);
        },
        "a second top-level value");
}
#endif

} // namespace
} // namespace degitx::json
