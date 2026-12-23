#include <degitx/core/array.hpp>
#include <degitx/core/result.hpp>
#include <degitx/core/time.hpp>
#include <degitx/json/bind.hpp>
#include <degitx/json/parse.hpp>
#include <degitx/json/value.hpp>
#include <degitx/json/writer.hpp>

#include <gtest/gtest.h>

#include <array>
#include <charconv>
#include <cstdint>
#include <deque>
#include <format>
#include <map>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace degitx::json {
namespace {

enum class Color : std::uint8_t {
    red,
    green,
    blue
};
DEGITX_JSON_ENUM(Color, red, green, blue);

// Names that are not identifiers: the table is written by hand.
enum class State : std::int8_t {
    in_progress,
    done
};
constexpr auto degitx_json_enum(const State*) noexcept {
    return std::array{enumerator(State::in_progress, "in-progress"),
                      enumerator(State::done, "done")};
}

struct Author {
    std::string name;
    std::optional<std::string> email;

    bool operator==(const Author&) const = default;
};
DEGITX_JSON_FIELDS(Author, name, email);

struct Item {
    std::string title;
    std::int64_t id = 0;
    double score = 0;
    bool read = false;
    Color color = Color::red;
    std::vector<std::string> tags;
    std::optional<Author> author;
    std::map<std::string, int> counters;
    std::array<int, 2> size{};
    UtcTime published{};
    Value extra;

    bool operator==(const Item&) const = default;
};
DEGITX_JSON_FIELDS(Item, title, id, score, read, color, tags, author, counters, size, published,
                   extra);

struct Entry {
    std::string title;
    std::uint16_t port = 0;
    std::optional<Color> color;
};
DEGITX_JSON_FIELDS(Entry, title, port, color);

struct Feed {
    std::vector<Entry> items;
    std::map<std::string, std::string> headers;
};
DEGITX_JSON_FIELDS(Feed, items, headers);

struct ServerConfig {
    std::string host = "localhost";
    std::uint16_t port = 8080;
    std::vector<std::string> plugins;
};
DEGITX_JSON_FIELDS(ServerConfig, host, port, plugins);

struct AppConfig {
    ServerConfig server;
    State state = State::done;
};
DEGITX_JSON_FIELDS(AppConfig, server, state);

// JSON names that are not member names, and a member that is not bound.
struct Header {
    std::string content_type;
    int cached = 0;
};
constexpr auto degitx_json_fields(const Header*) noexcept {
    return std::tuple{field("Content-Type", &Header::content_type)};
}

struct Base {
    int a = 0;
};
struct Derived : Base {
    int b = 0;
};
DEGITX_JSON_FIELDS(Derived, a, b);

// A type with a hand-written Codec (below, outside the anonymous namespace).
struct Rgb {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;

    bool operator==(const Rgb&) const = default;
};

struct Theme {
    Rgb background;
    std::vector<Rgb> palette;
};
DEGITX_JSON_FIELDS(Theme, background, palette);

struct Tree {
    int value = 0;
    std::vector<Tree> children;
};
DEGITX_JSON_FIELDS(Tree, value, children);

struct Unbound {};

} // namespace

// "#rrggbb".
template <>
struct Codec<Rgb> {
    static void write(Writer& out, const Rgb& value) {
        out.value(std::format("#{:02x}{:02x}{:02x}", value.r, value.g, value.b));
    }
    static Status read(const Value& in, Rgb& out, Decoder& decoder) {
        const std::optional<std::string_view> text = in.get_string();
        if (!text || text->size() != 7 || text->front() != '#') {
            return decoder.type_error("hex color", in);
        }
        std::array<std::uint8_t, 3> channels{};
        for (std::size_t i = 0; i < 3; ++i) {
            const std::string_view digits = text->substr(1 + (2 * i), 2);
            const auto [end, error] =
                std::from_chars(digits.data(), digits.data() + 2, channels[i], 16);
            if (error != std::errc{} || end != digits.data() + 2) {
                return decoder.type_error("hex color", in);
            }
        }
        out = {.r = channels[0], .g = channels[1], .b = channels[2]};
        return {};
    }
};

namespace {

static_assert(Encodable<Item> && Decodable<Item>);
static_assert(Encodable<std::string_view> && !Decodable<std::string_view>);
static_assert(Encodable<std::vector<std::optional<int>>>);
static_assert(!Encodable<Unbound> && !Decodable<Unbound>);
static_assert(!Encodable<std::vector<Unbound>> && !Decodable<std::vector<Unbound>>);
static_assert(!Encodable<int*>);

template <class T>
std::string error_of(std::string_view text, const ParseOptions& parse_options = {},
                     const DecodeOptions& options = {}) {
    Result<T> result = parse<T>(text, parse_options, options);
    return result ? "ok" : result.error().message();
}

Item sample_item() {
    Item item;
    item.title = "First";
    item.id = 7;
    item.score = 0.5;
    item.read = true;
    item.color = Color::green;
    item.tags = {"a", "b"};
    item.author = Author{.name = "Ann", .email = std::nullopt};
    item.counters = {{"x", 1}, {"y", 2}};
    item.size = {3, 4};
    item.published = parse_rfc3339("2024-02-29T13:05:09.250Z").value();
    item.extra = {{"k", {1, nullptr}}};
    return item;
}

constexpr std::string_view kSampleText =
    R"({"title":"First","id":7,"score":0.5,"read":true,"color":"green","tags":["a","b"],)"
    R"("author":{"name":"Ann"},"counters":{"x":1,"y":2},"size":[3,4],)"
    R"("published":"2024-02-29T13:05:09.250Z","extra":{"k":[1,null]}})";

TEST(JsonBindTest, WritesFieldsInOrderAndOmitsEmptyOptionals) {
    EXPECT_EQ(write(sample_item()), kSampleText);
    EXPECT_EQ(write(Author{.name = "Ann", .email = "a@example.org"}, {.indent = 2}),
              "{\n  \"name\": \"Ann\",\n  \"email\": \"a@example.org\"\n}");
    std::string out = "items: ";
    write(out, std::vector<Color>{Color::red, Color::blue});
    EXPECT_EQ(out, R"(items: ["red","blue"])");
}

TEST(JsonBindTest, RoundTripsThroughTextAndValues) {
    const Item item = sample_item();
    Result<Item> parsed = parse<Item>(kSampleText);
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_EQ(*parsed, item);

    const Value node = to_value(item);
    EXPECT_EQ(node["author"]["name"].get<std::string_view>(), "Ann");
    EXPECT_FALSE(node["author"].contains("email"));
    EXPECT_EQ(node, parse(kSampleText).value());
    Result<Item> back = from_value<Item>(node);
    ASSERT_TRUE(back) << back.error().message();
    EXPECT_EQ(*back, item);
}

TEST(JsonBindTest, ToValueUsesTheAllocator) {
    std::pmr::monotonic_buffer_resource arena;
    const Value node = to_value(sample_item(), &arena);
    EXPECT_EQ(node.get_allocator().resource(), &arena);
    EXPECT_EQ(node["tags"][1].get_allocator().resource(), &arena);
}

TEST(JsonBindTest, ErrorsNameThePath) {
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"title":"a","port":1},{"title":5,"port":1}],
                                 "headers":{}})"),
              "items[1].title: expected string, got 5");
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"title":"a","port":70000}],"headers":{}})"),
              "items[0].port: expected integer in [0, 65535], got 70000");
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"title":"a","port":1.5}],"headers":{}})"),
              "items[0].port: expected integer, got 1.5");
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"title":"a","port":"80"}],"headers":{}})"),
              R"(items[0].port: expected integer, got "80")");
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"title":"a","port":1,"color":"purple"}],
                                 "headers":{}})"),
              R"(items[0].color: expected one of "red", "green", "blue", got "purple")");
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"port":1}],"headers":{}})"),
              "items[0].title: missing field");
    EXPECT_EQ(error_of<Feed>(R"({"items":[{"title":null,"port":1}],"headers":{}})"),
              "items[0].title: expected string, got null");
    EXPECT_EQ(error_of<Feed>(R"({"items":[],"headers":{"a b":1}})"),
              R"(headers["a b"]: expected string, got 1)");
    EXPECT_EQ(error_of<Feed>(R"({"items":[],"headers":{"Content-Type":true}})"),
              "headers.Content-Type: expected string, got true");
    EXPECT_EQ(error_of<Feed>(R"({"items":{},"headers":{}})"), "items: expected array, got object");
    EXPECT_EQ(error_of<Feed>(R"({"items":[]})"), "headers: missing field");
    EXPECT_EQ(error_of<Feed>("[]"), "expected object, got array");
    EXPECT_EQ(error_of<std::vector<Feed>>(R"([{"items":[[]],"headers":{}}])"),
              "[0].items[0]: expected object, got array");
    // Long strings are cut in messages.
    EXPECT_EQ(error_of<int>('"' + std::string(40, 'x') + '"'),
              std::format(R"(expected integer, got "{}"...)", std::string(32, 'x')));
    // Syntax errors are those of parse().
    EXPECT_EQ(error_of<Feed>(R"({"items":)"),
              "invalid JSON at line 1, column 10: expected a value");
}

TEST(JsonBindTest, ErrorsHaveParseErrorCode) {
    const Result<Feed> result = parse<Feed>("[]");
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), Errc::parse_error);
}

TEST(JsonBindTest, UnknownFieldsArePolicy) {
    constexpr std::string_view kText = R"({"items":[{"title":"a","port":1,"prot":2}],
                                           "headers":{}})";
    EXPECT_EQ(error_of<Feed>(kText), "ok");
    EXPECT_EQ(error_of<Feed>(kText, {}, {.unknown_fields = UnknownFields::error}),
              "items[0].prot: unknown field");
    // Maps take any key.
    EXPECT_EQ(error_of<Feed>(R"({"items":[],"headers":{"x":"1"}})", {},
                             {.unknown_fields = UnknownFields::error}),
              "ok");
}

TEST(JsonBindTest, ConfigurationKeepsDefaults) {
    constexpr std::string_view kText = R"({
        // Only what differs from the defaults.
        "server": {"port": 9000, "plugins": ["rss",],},
    })";
    Result<AppConfig> config =
        parse<AppConfig>(kText, ParseOptions::jsonc(), DecodeOptions::config());
    ASSERT_TRUE(config) << config.error().message();
    EXPECT_EQ(config->server.host, "localhost");
    EXPECT_EQ(config->server.port, 9000);
    EXPECT_EQ(config->server.plugins, std::vector<std::string>{"rss"});
    EXPECT_EQ(config->state, State::done);

    EXPECT_EQ(error_of<AppConfig>(R"({"server":{"prot":1}})", {}, DecodeOptions::config()),
              "server.prot: unknown field");
    EXPECT_EQ(error_of<AppConfig>(R"({"server":{}})"), "server.host: missing field");
}

TEST(JsonBindTest, ReadsIntoAnExistingObject) {
    Item item = sample_item();
    const Value patch = parse(R"({"tags":["new"],"author":{"email":"a@b.c"}})").value();
    const Status status = from_value(patch, item, {.missing_fields = MissingFields::keep});
    ASSERT_TRUE(status) << status.error().message();
    EXPECT_EQ(item.title, "First");                        // absent: kept
    EXPECT_EQ(item.tags, std::vector<std::string>{"new"}); // containers are replaced
    ASSERT_TRUE(item.author);
    EXPECT_EQ(item.author->name, "Ann"); // optional with a value: read in place
    EXPECT_EQ(item.author->email, "a@b.c");

    ASSERT_TRUE(from_value(parse(R"({"author":null})").value(), item,
                           {.missing_fields = MissingFields::keep}));
    EXPECT_FALSE(item.author); // null resets
}

TEST(JsonBindTest, OptionalFields) {
    Result<Entry> entry = parse<Entry>(R"({"title":"a","port":1})");
    ASSERT_TRUE(entry);
    EXPECT_FALSE(entry->color);
    entry = parse<Entry>(R"({"title":"a","port":1,"color":null})");
    ASSERT_TRUE(entry);
    EXPECT_FALSE(entry->color);
    entry = parse<Entry>(R"({"title":"a","port":1,"color":"blue"})");
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->color, Color::blue);
    // Outside structs an empty optional is null.
    EXPECT_EQ(write(std::vector<std::optional<int>>{1, std::nullopt}), "[1,null]");
    EXPECT_EQ(parse<std::optional<int>>("null").value(), std::nullopt);
}

TEST(JsonBindTest, Enums) {
    EXPECT_EQ(write(State::in_progress), R"("in-progress")");
    EXPECT_EQ(parse<State>(R"("in-progress")").value(), State::in_progress);
    EXPECT_EQ(error_of<State>(R"("in_progress")"),
              R"(expected one of "in-progress", "done", got "in_progress")");
    // A value outside the table is written as its number and does not read back.
    EXPECT_EQ(write(static_cast<Color>(7)), "7");
    EXPECT_EQ(write(static_cast<State>(-2)), "-2");
    EXPECT_EQ(error_of<Color>("7"), R"(expected one of "red", "green", "blue", got 7)");
}

TEST(JsonBindTest, Numbers) {
    EXPECT_EQ(parse<std::int8_t>("-128").value(), -128);
    EXPECT_EQ(error_of<std::int8_t>("300"), "expected integer in [-128, 127], got 300");
    EXPECT_EQ(error_of<std::uint64_t>("-1"), "expected non-negative integer, got -1");
    EXPECT_EQ(error_of<std::uint32_t>("-1"), "expected integer in [0, 4294967295], got -1");
    EXPECT_EQ(error_of<int>("3000000000"),
              "expected integer in [-2147483648, 2147483647], got 3000000000");
    EXPECT_EQ(parse<std::uint64_t>("18446744073709551615").value(), UINT64_MAX);
    EXPECT_EQ(error_of<std::int64_t>("18446744073709551615"),
              "expected integer, got 18446744073709551615");
    EXPECT_EQ(error_of<std::int64_t>("1e20"), "expected integer, got 1e+20");
    EXPECT_EQ(parse<double>("3").value(), 3.0);
    EXPECT_EQ(parse<float>("0.5").value(), 0.5F);
    EXPECT_EQ(error_of<float>("1e300"), "expected number in the range of float, got 1e+300");
    EXPECT_EQ(error_of<double>("true"), "expected number, got true");
    EXPECT_EQ(error_of<bool>("1"), "expected boolean, got 1");
    EXPECT_EQ(write(-0.0), "-0.0");
}

TEST(JsonBindTest, Strings) {
    EXPECT_EQ(write(std::string_view("a\"b")), R"("a\"b")");
    EXPECT_EQ(write(std::string("x")), R"("x")");
    const char* text = "c";
    EXPECT_EQ(write(text), R"("c")");
    std::pmr::monotonic_buffer_resource arena;
    std::pmr::string out(&arena);
    ASSERT_TRUE(from_value(Value("pmr"), out));
    EXPECT_EQ(out, "pmr");
    EXPECT_EQ(out.get_allocator().resource(), &arena);
}

TEST(JsonBindTest, Containers) {
    EXPECT_EQ(parse<std::vector<int>>("[1,2]").value(), (std::vector<int>{1, 2}));
    EXPECT_EQ(parse<std::deque<int>>("[3]").value(), std::deque<int>{3});
    EXPECT_EQ(parse<std::vector<bool>>("[true,false]").value(), (std::vector<bool>{true, false}));
    EXPECT_EQ(write(std::vector<bool>{true, false}), "[true,false]");
    const degitx::Array<int, 4> small = parse<degitx::Array<int, 4>>("[1,2,3,4,5]").value();
    EXPECT_EQ(small.size(), 5U);
    EXPECT_EQ(write(small), "[1,2,3,4,5]");

    EXPECT_EQ((parse<std::array<int, 2>>("[1,2]").value()), (std::array<int, 2>{1, 2}));
    EXPECT_EQ((error_of<std::array<int, 2>>("[1]")), "expected array of 2 elements, got array");
    EXPECT_EQ((error_of<std::array<int, 1>>("{}")), "expected array of 1 element, got object");
    EXPECT_EQ((error_of<std::array<int, 2>>("[1,true]")), "[1]: expected integer, got true");

    const auto map = parse<std::unordered_map<std::string, double>>(R"({"a":1,"b":2.5})").value();
    EXPECT_EQ(map.size(), 2U);
    EXPECT_EQ(map.at("b"), 2.5);
    EXPECT_EQ(write(std::map<std::string, std::vector<int>>{{"k", {1}}}), R"({"k":[1]})");
    EXPECT_EQ((error_of<std::map<std::string, int>>(R"({"k":"v"})")),
              R"(k: expected integer, got "v")");

    std::vector<int> existing{9, 9, 9};
    ASSERT_TRUE(from_value(Value(json::array({1})), existing));
    EXPECT_EQ(existing, std::vector<int>{1});
}

TEST(JsonBindTest, AnyJsonAndTimes) {
    EXPECT_EQ(parse<Value>(R"({"a":[1]})").value(), Value({{"a", {1}}}));
    EXPECT_EQ(write(Value({{"a", 1}})), R"({"a":1})");
    const UtcTime time = parse<UtcTime>(R"("2024-02-29T15:05:09+02:00")").value();
    EXPECT_EQ(write(time), R"("2024-02-29T13:05:09Z")");
    EXPECT_EQ(error_of<UtcTime>(R"("yesterday")"), R"(expected RFC 3339 time, got "yesterday")");
    EXPECT_EQ(error_of<UtcTime>("0"), "expected RFC 3339 time, got 0");
}

TEST(JsonBindTest, RenamedFieldsAndBaseMembers) {
    EXPECT_EQ(write(Header{.content_type = "text/plain", .cached = 1}),
              R"({"Content-Type":"text/plain"})");
    Result<Header> header = parse<Header>(R"({"Content-Type":"a/b"})");
    ASSERT_TRUE(header);
    EXPECT_EQ(header->content_type, "a/b");
    EXPECT_EQ(error_of<Header>("{}"), "Content-Type: missing field");

    Derived derived;
    derived.a = 1;
    derived.b = 2;
    EXPECT_EQ(write(derived), R"({"a":1,"b":2})");
    Result<Derived> back = parse<Derived>(R"({"a":3,"b":4})");
    ASSERT_TRUE(back);
    EXPECT_EQ(back->a, 3);
    EXPECT_EQ(back->b, 4);
}

TEST(JsonBindTest, CustomCodec) {
    const Theme theme{.background = {.r = 0x12, .g = 0xab, .b = 0xff}, .palette = {{}, {.r = 1}}};
    const std::string text = write(theme);
    EXPECT_EQ(text, R"({"background":"#12abff","palette":["#000000","#010000"]})");
    Result<Theme> back = parse<Theme>(text);
    ASSERT_TRUE(back);
    EXPECT_EQ(back->background, theme.background);
    EXPECT_EQ(back->palette, theme.palette);
    EXPECT_EQ(error_of<Theme>(R"({"background":"#12abff","palette":["#00000g"]})"),
              R"(palette[0]: expected hex color, got "#00000g")");
}

TEST(JsonBindTest, RecursiveTypes) {
    constexpr std::string_view kText = R"({"value":1,"children":[{"value":2,"children":[]}]})";
    Result<Tree> tree = parse<Tree>(kText);
    ASSERT_TRUE(tree) << tree.error().message();
    ASSERT_EQ(tree->children.size(), 1U);
    EXPECT_EQ(tree->children[0].value, 2);
    EXPECT_EQ(write(*tree), kText);
    EXPECT_EQ(error_of<Tree>(R"({"value":1,"children":[{"value":2,"children":[{"value":"x"}]}]})"),
              R"(children[0].children[0].value: expected integer, got "x")");
}

TEST(JsonBindTest, DecoderPath) {
    Decoder decoder;
    EXPECT_EQ(decoder.path(), "");
    EXPECT_EQ(decoder.error("bad").message(), "bad");
    EXPECT_EQ(decoder.member_error("a b", "bad").message(), R"(["a b"]: bad)");
    EXPECT_EQ(decoder.member_error("0", "bad").message(), R"(["0"]: bad)");
    EXPECT_EQ(decoder.member_error("", "bad").message(), R"([""]: bad)");
}

} // namespace
} // namespace degitx::json
