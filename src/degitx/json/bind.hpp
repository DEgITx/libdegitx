#pragma once

// Struct binding: C++ types to and from JSON.
//
//   enum class Color { red, green, blue };
//   DEGITX_JSON_ENUM(Color, red, green, blue);         // written as "red", "green", "blue"
//
//   struct Item {
//       std::string title;
//       std::optional<std::string> url;                 // may be absent or null
//       std::vector<std::string> tags;
//       Color color = Color::red;
//   };
//   DEGITX_JSON_FIELDS(Item, title, url, tags, color);  // namespace scope, next to Item
//
//   std::string text = json::write(item);               // {"title":"x","tags":[],"color":"red"}
//   DEGITX_TRY_ASSIGN(Item item, json::parse<Item>(text));
//   Result<Item> same = json::from_value<Item>(doc["item"]);
//   json::Value node = json::to_value(item);
//
//   // Configuration: JSONC, absent fields keep their defaults, unknown fields are errors.
//   json::parse<AppConfig>(text, json::ParseOptions::jsonc(), json::DecodeOptions::config());
//
// Reading errors (Errc::parse_error) name the place and the problem:
//   items[3].title: expected string, got 5
//   server.port: expected integer in [0, 65535], got 70000
//   color: expected one of "red", "green", "blue", got "purple"
//   headers["Content-Type"]: missing field
//
// Supported types:
//   bool; integers (range-checked); float, double; std::string with any allocator;
//   std::string_view and const char* (writing only); std::optional; sequences (std::vector,
//   std::deque, degitx::Array, ...: anything with clear() and push_back()); std::array (exact
//   length); maps with std::string keys (std::map, std::unordered_map); json::Value (any JSON);
//   UtcTime (an RFC 3339 string); enums with DEGITX_JSON_ENUM; structs with DEGITX_JSON_FIELDS;
//   any type with a Codec specialization.
//
// Structs:
//   - writing: an object with the fields in the listed order; an empty std::optional field is
//     omitted;
//   - reading: the input must be an object; fields are looked up by name, in any order:
//     - an absent field is an error ("missing field") unless it is a std::optional or
//       DecodeOptions::missing_fields is MissingFields::keep: then the field keeps its value,
//       so default member initializers act as defaults;
//     - null is accepted only by std::optional fields (it resets them);
//     - members without a field are ignored, or an error ("unknown field") with
//       UnknownFields::error.
//   - Other JSON names, or a subset of the members: write the function the macro generates by
//     hand, in the namespace of the type:
//       constexpr auto degitx_json_fields(const Header*) noexcept {
//           return std::tuple{json::field("Content-Type", &Header::content_type)};
//       }
//     For enums with other names, degitx_json_enum(const E*) returns
//     std::array{json::enumerator(E::in_progress, "in-progress"), ...}.
//   - Members of a base class are listed like the others: DEGITX_JSON_FIELDS(Derived, base_a, b);
//   - the hand-written functions must be constexpr, like the generated ones.
//
// Enums are written by name. A value missing from the table (a cast) is written as its number
// rather than failing, and reading it back is an error.
//
// Custom types: specialize Codec in namespace degitx::json.
//   template <>
//   struct Codec<Rgb> {
//       static void write(Writer& out, const Rgb& value);                // exactly one value
//       static Status read(const Value& in, Rgb& out, Decoder& decoder); // decoder.error(...)
//   };
// Inside read(), decoder.decode_member / decode_element decode nested values with the path
// extended, and decoder.type_error("hex color", in) reports a mismatch.
//
// Reading assigns into an existing object: containers are replaced, std::optional fields that
// hold a value are decoded in place, and on an error the target may be partly updated.
// Writing and reading recurse over nesting; parsed input is bounded by ParseOptions::max_depth.
// Thread-safety: the functions use only their arguments.

#include <degitx/core/array.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/function_ref.hpp>
#include <degitx/core/result.hpp>
#include <degitx/core/time.hpp>
#include <degitx/json/detail/for_each.hpp>
#include <degitx/json/parse.hpp>
#include <degitx/json/reader.hpp>
#include <degitx/json/value.hpp>
#include <degitx/json/writer.hpp>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace degitx::json {

// What reading does with input members that have no field.
enum class UnknownFields : std::uint8_t {
    ignore,
    error
};

// What reading does with fields that are absent from the input (std::optional fields may
// always be absent).
enum class MissingFields : std::uint8_t {
    error,
    keep // the field keeps its current value: its default for a new object
};

struct DecodeOptions {
    UnknownFields unknown_fields = UnknownFields::ignore;
    MissingFields missing_fields = MissingFields::error;

    // For configuration files: absent fields keep their defaults, unknown fields are typos.
    [[nodiscard]] static constexpr DecodeOptions config() noexcept {
        return {.unknown_fields = UnknownFields::error, .missing_fields = MissingFields::keep};
    }
};

// How T is written and read. Not defined for unsupported types; specialize it for custom ones
// (see the top of this file).
template <class T>
struct Codec {};

class Decoder;

template <class T>
concept Encodable = requires(Writer& out, const T& value) { Codec<T>::write(out, value); };

template <class T>
concept Decodable = requires(const Value& in, T& out, Decoder& decoder) {
    { Codec<T>::read(in, out, decoder) } -> std::same_as<Status>;
};

// Reading state: the options and the path from the root to the value being read, so that
// errors say where they happened. One per top-level read; Codec::read receives it.
class Decoder {
public:
    explicit Decoder(const DecodeOptions& options = {}) noexcept : options_(options) {}

    [[nodiscard]] const DecodeOptions& options() const noexcept { return options_; }

    template <Decodable T>
    [[nodiscard]] Status decode(const Value& in, T& out) {
        return Codec<T>::read(in, out, *this);
    }
    // Decodes member `key` / element `index` of the current value: errors inside name it.
    template <Decodable T>
    [[nodiscard]] Status decode_member(const Value& in, std::string_view key, T& out) {
        path_.push_back(Segment{.key = key, .index = 0, .is_index = false});
        Status status = Codec<T>::read(in, out, *this);
        path_.pop_back();
        return status;
    }
    template <Decodable T>
    [[nodiscard]] Status decode_element(const Value& in, std::size_t index, T& out) {
        path_.push_back(Segment{.key = {}, .index = index, .is_index = true});
        Status status = Codec<T>::read(in, out, *this);
        path_.pop_back();
        return status;
    }

    // Errc::parse_error "<path>: <what>", or just "<what>" at the root.
    [[nodiscard]] DEGITX_API Error error(std::string_view what) const;
    // The same for member `key` of the current value (missing and unknown fields).
    [[nodiscard]] DEGITX_API Error member_error(std::string_view key, std::string_view what) const;
    // "expected <expected>, got <got>"; got is shown as null, true, a number, a string (the
    // first 32 bytes), "array" or "object".
    [[nodiscard]] DEGITX_API Error type_error(std::string_view expected, const Value& got) const;
    // The current path, e.g. items[3].title; empty at the root.
    [[nodiscard]] DEGITX_API std::string path() const;

private:
    struct Segment {
        std::string_view key;
        std::size_t index = 0;
        bool is_index = false;
    };

    DEGITX_API void append_path(std::string& out) const;

    DecodeOptions options_;
    degitx::Array<Segment, 16> path_;
};

// --- Field and enumerator tables (what the macros generate) -------------------------------

template <class Owner, class T>
struct Field {
    std::string_view name;
    T Owner::* member;
};

template <class Owner, class T>
[[nodiscard]] constexpr Field<Owner, T> field(std::string_view name, T Owner::* member) noexcept {
    return {name, member};
}

template <class E>
    requires std::is_enum_v<E>
[[nodiscard]] constexpr std::pair<E, std::string_view> enumerator(E value,
                                                                  std::string_view name) noexcept {
    return {value, name};
}

namespace detail {

template <class T>
concept HasFields = std::is_class_v<T> && requires {
    { degitx_json_fields(static_cast<const T*>(nullptr)) };
};

template <class T>
concept HasEnumNames = std::is_enum_v<T> && requires {
    { degitx_json_enum(static_cast<const T*>(nullptr)) };
};

template <class C>
concept Sequence = !std::convertible_to<const C&, std::string_view> &&
                   requires(C& c, const C& cc, typename C::value_type&& element) {
                       cc.begin();
                       cc.end();
                       c.clear();
                       c.push_back(std::move(element));
                   };

template <class M>
concept StringKeyMap =
    requires { typename M::mapped_type; } && std::same_as<typename M::key_type, std::string> &&
    requires(M& m, std::string&& key, typename M::mapped_type&& value) {
        m.clear();
        m.emplace(std::move(key), std::move(value));
    };

template <class T>
inline constexpr bool kIsOptional = false;
template <class T>
inline constexpr bool kIsOptional<std::optional<T>> = true;

// "expected integer in [min, max], got 300" for an integer out of range, "expected integer,
// got ..." for anything else (and for the full int64 range).
[[nodiscard]] DEGITX_API Error integer_error(const Decoder& decoder, const Value& got,
                                             std::int64_t min, std::uint64_t max);
// "expected one of "a", "b", got ...".
[[nodiscard]] DEGITX_API Error enum_error(const Decoder& decoder, const Value& got,
                                          std::span<const std::string_view> names);

// Parses `text` into a temporary arena (a stack buffer first) and passes the document to `use`.
[[nodiscard]] DEGITX_API Status with_document(std::string_view text, const ParseOptions& options,
                                              FunctionRef<Status(const Value&)> use);

// Parses text this library wrote; a failure is a bug (checked).
[[nodiscard]] DEGITX_API Value parse_written(std::string_view text,
                                             const Value::allocator_type& alloc);

} // namespace detail

// --- Codecs for standard types ---------------------------------------------------------------

template <>
struct Codec<bool> {
    static void write(Writer& out, bool value) { out.value(value); }
    DEGITX_API static Status read(const Value& in, bool& out, Decoder& decoder);
};

template <detail::NumberInteger T>
struct Codec<T> {
    static void write(Writer& out, T value) { out.value(value); }
    static Status read(const Value& in, T& out, Decoder& decoder) {
        if (const std::optional<T> number = in.get<T>()) {
            out = *number;
            return {};
        }
        return detail::integer_error(decoder, in, (std::numeric_limits<T>::min)(),
                                     (std::numeric_limits<T>::max)());
    }
};

template <std::floating_point T>
struct Codec<T> {
    static void write(Writer& out, T value) { out.value(value); }
    static Status read(const Value& in, T& out, Decoder& decoder) {
        if (const std::optional<T> number = in.get<T>()) {
            out = *number;
            return {};
        }
        return decoder.type_error(in.is_number() ? "number in the range of float" : "number", in);
    }
};

template <class Alloc>
struct Codec<std::basic_string<char, std::char_traits<char>, Alloc>> {
    using Text = std::basic_string<char, std::char_traits<char>, Alloc>;
    static void write(Writer& out, const Text& value) { out.value(std::string_view(value)); }
    static Status read(const Value& in, Text& out, Decoder& decoder) {
        const std::optional<std::string_view> text = in.get_string();
        if (!text) {
            return decoder.type_error("string", in);
        }
        out.assign(text->data(), text->size());
        return {};
    }
};

template <>
struct Codec<std::string_view> {
    static void write(Writer& out, std::string_view value) { out.value(value); }
};

template <>
struct Codec<const char*> {
    static void write(Writer& out, const char* value) { out.value(value); } // not null
};

template <>
struct Codec<Value> {
    static void write(Writer& out, const Value& value) { out.value(value); }
    static Status read(const Value& in, Value& out, Decoder& /*decoder*/) {
        out = in;
        return {};
    }
};

template <>
struct Codec<UtcTime> {
    DEGITX_API static void write(Writer& out, UtcTime value);
    DEGITX_API static Status read(const Value& in, UtcTime& out, Decoder& decoder);
};

template <class T>
struct Codec<std::optional<T>> {
    static void write(Writer& out, const std::optional<T>& value)
        requires Encodable<T>
    {
        if (value) {
            Codec<T>::write(out, *value);
        } else {
            out.null();
        }
    }
    static Status read(const Value& in, std::optional<T>& out, Decoder& decoder)
        requires Decodable<T> && std::default_initializable<T>
    {
        if (in.is_null()) {
            out.reset();
            return {};
        }
        if (!out) {
            out.emplace();
        }
        return Codec<T>::read(in, *out, decoder);
    }
};

template <detail::Sequence C>
struct Codec<C> {
    using Element = typename C::value_type;

    static void write(Writer& out, const C& value)
        requires Encodable<Element>
    {
        out.begin_array();
        for (const auto& element : value) {
            Codec<Element>::write(out, element);
        }
        out.end_array();
    }
    static Status read(const Value& in, C& out, Decoder& decoder)
        requires Decodable<Element> && std::default_initializable<Element>
    {
        const Array* array = in.get_array();
        if (array == nullptr) {
            return decoder.type_error("array", in);
        }
        out.clear();
        if constexpr (requires { out.reserve(array->size()); }) {
            out.reserve(array->size());
        }
        for (std::size_t i = 0; i < array->size(); ++i) {
            Element element{};
            DEGITX_TRY(decoder.decode_element((*array)[i], i, element));
            out.push_back(std::move(element));
        }
        return {};
    }
};

template <class T, std::size_t N>
struct Codec<std::array<T, N>> {
    static void write(Writer& out, const std::array<T, N>& value)
        requires Encodable<T>
    {
        out.begin_array();
        for (const T& element : value) {
            Codec<T>::write(out, element);
        }
        out.end_array();
    }
    static Status read(const Value& in, std::array<T, N>& out, Decoder& decoder)
        requires Decodable<T>
    {
        const Array* array = in.get_array();
        if (array == nullptr || array->size() != N) {
            return decoder.type_error(N == 1 ? std::string("array of 1 element")
                                             : std::format("array of {} elements", N),
                                      in);
        }
        for (std::size_t i = 0; i < N; ++i) {
            DEGITX_TRY(decoder.decode_element((*array)[i], i, out[i]));
        }
        return {};
    }
};

template <detail::StringKeyMap M>
struct Codec<M> {
    using Mapped = typename M::mapped_type;

    static void write(Writer& out, const M& value)
        requires Encodable<Mapped>
    {
        out.begin_object();
        for (const auto& [key, element] : value) {
            out.key(key);
            Codec<Mapped>::write(out, element);
        }
        out.end_object();
    }
    static Status read(const Value& in, M& out, Decoder& decoder)
        requires Decodable<Mapped> && std::default_initializable<Mapped>
    {
        const Object* object = in.get_object();
        if (object == nullptr) {
            return decoder.type_error("object", in);
        }
        out.clear();
        for (const Member& member : *object) {
            Mapped element{};
            DEGITX_TRY(decoder.decode_member(member.value(), member.key(), element));
            out.emplace(std::string(member.key()), std::move(element));
        }
        return {};
    }
};

// --- Enums and structs ---------------------------------------------------------------------

template <detail::HasEnumNames E>
struct Codec<E> {
    static constexpr auto kNames = degitx_json_enum(static_cast<const E*>(nullptr));

    static void write(Writer& out, E value) {
        for (const auto& [enumerator, name] : kNames) {
            if (enumerator == value) {
                out.value(name);
                return;
            }
        }
        using Underlying = std::underlying_type_t<E>;
        if constexpr (std::is_signed_v<Underlying>) {
            out.value(static_cast<std::int64_t>(value));
        } else {
            out.value(static_cast<std::uint64_t>(value));
        }
    }
    static Status read(const Value& in, E& out, Decoder& decoder) {
        if (const std::optional<std::string_view> text = in.get_string()) {
            for (const auto& [enumerator, name] : kNames) {
                if (name == *text) {
                    out = enumerator;
                    return {};
                }
            }
        }
        std::array<std::string_view, kNames.size()> names;
        for (std::size_t i = 0; i < kNames.size(); ++i) {
            names[i] = kNames[i].second;
        }
        return detail::enum_error(decoder, in, names);
    }
};

template <detail::HasFields T>
struct Codec<T> {
    static constexpr auto kFields = degitx_json_fields(static_cast<const T*>(nullptr));

    static void write(Writer& out, const T& value) {
        out.begin_object();
        std::apply([&](const auto&... field) { (write_field(out, value, field), ...); }, kFields);
        out.end_object();
    }

    static Status read(const Value& in, T& out, Decoder& decoder) {
        const Object* object = in.get_object();
        if (object == nullptr) {
            return decoder.type_error("object", in);
        }
        std::size_t found = 0;
        Status status;
        // Stops at the first failing field.
        std::apply(
            [&](const auto&... field) {
                static_cast<void>((read_field(*object, out, field, decoder, found, status) && ...));
            },
            kFields);
        if (!status) {
            return status;
        }
        // Keys are unique, so every member matched a field unless fewer were found.
        if (found != object->size() && decoder.options().unknown_fields == UnknownFields::error) {
            for (const Member& member : *object) {
                const bool known = std::apply(
                    [&](const auto&... field) { return ((field.name == member.key()) || ...); },
                    kFields);
                if (!known) {
                    return decoder.member_error(member.key(), "unknown field");
                }
            }
        }
        return {};
    }

private:
    template <class Owner, class F>
    static void write_field(Writer& out, const T& value, const Field<Owner, F>& field) {
        static_assert(Encodable<F>, "json: no Codec can write the type of this field");
        const F& member = value.*field.member;
        if constexpr (detail::kIsOptional<F>) {
            if (!member) {
                return;
            }
        }
        out.key(field.name);
        Codec<F>::write(out, member);
    }

    template <class Owner, class F>
    static bool read_field(const Object& object, T& out, const Field<Owner, F>& field,
                           Decoder& decoder, std::size_t& found, Status& status) {
        static_assert(Decodable<F>, "json: no Codec can read the type of this field");
        const Value* member = object.find(field.name);
        if (member == nullptr) {
            if constexpr (!detail::kIsOptional<F>) {
                if (decoder.options().missing_fields == MissingFields::error) {
                    status = decoder.member_error(field.name, "missing field");
                    return false;
                }
            }
            return true;
        }
        ++found;
        status = decoder.decode_member(*member, field.name, out.*field.member);
        return status.has_value();
    }
};

// --- Entry points ----------------------------------------------------------------------------

// Writes `value` as one JSON value; for use inside Codec::write.
template <Encodable T>
void encode(Writer& out, const T& value) {
    Codec<T>::write(out, value);
}

// JSON text for `value` (write(const Value&) in writer.hpp covers documents).
template <Encodable T>
    requires(!std::same_as<T, Value>)
[[nodiscard]] std::string write(const T& value, const WriteOptions& options = {}) {
    std::string out;
    Writer writer(out, options);
    Codec<T>::write(writer, value);
    return out;
}

// Appends the JSON text for `value` to `out`.
template <Encodable T>
    requires(!std::same_as<T, Value>)
void write(std::string& out, const T& value, const WriteOptions& options = {}) {
    Writer writer(out, options);
    Codec<T>::write(writer, value);
}

// `value` as a document. Goes through JSON text: meant for building documents, not hot paths.
template <Encodable T>
[[nodiscard]] Value to_value(const T& value, const Value::allocator_type& alloc = {}) {
    std::string text;
    Writer writer(text);
    Codec<T>::write(writer, value);
    return detail::parse_written(text, alloc);
}

// Reads `in` into `out` (see the top of this file for what is replaced and kept).
template <Decodable T>
[[nodiscard]] Status from_value(const Value& in, T& out, const DecodeOptions& options = {}) {
    Decoder decoder(options);
    return Codec<T>::read(in, out, decoder);
}

// Reads `in` into a new T.
template <Decodable T>
    requires std::default_initializable<T>
[[nodiscard]] Result<T> from_value(const Value& in, const DecodeOptions& options = {}) {
    T out{};
    DEGITX_TRY(from_value(in, out, options));
    return out;
}

// Parses `text` and reads it into a new T: json::parse<Item>(text). Syntax errors are those of
// parse(); the document lives in a temporary arena, so small inputs do not touch the heap
// beyond what T itself allocates.
template <Decodable T>
    requires std::default_initializable<T>
[[nodiscard]] Result<T> parse(std::string_view text, const ParseOptions& parse_options = {},
                              const DecodeOptions& options = {}) {
    T out{};
    DEGITX_TRY(detail::with_document(text, parse_options, [&](const Value& document) {
        return from_value(document, out, options);
    }));
    return out;
}

} // namespace degitx::json

// Generates degitx_json_fields(const Type*), listing the members under their own names:
//   DEGITX_JSON_FIELDS(Item, title, url, tags);
// Use it at namespace scope in the namespace of Type, where argument-dependent lookup finds it.
// Up to 64 fields; Type must not contain a comma (use an alias for a template).
#define DEGITX_JSON_FIELDS(Type, ...)                                                              \
    constexpr auto degitx_json_fields(const Type*) noexcept {                                      \
        return ::std::tuple{                                                                       \
            DEGITX_JSON_DETAIL_FOR_EACH(DEGITX_JSON_DETAIL_FIELD, Type, __VA_ARGS__)};             \
    }                                                                                              \
    static_assert(true, "a ';' follows the macro")

// Generates degitx_json_enum(const Type*), naming the enumerators by their own names:
//   DEGITX_JSON_ENUM(Color, red, green, blue);
// Same placement rules as DEGITX_JSON_FIELDS.
#define DEGITX_JSON_ENUM(Type, ...)                                                                \
    constexpr auto degitx_json_enum(const Type*) noexcept {                                        \
        return ::std::array{                                                                       \
            DEGITX_JSON_DETAIL_FOR_EACH(DEGITX_JSON_DETAIL_ENUMERATOR, Type, __VA_ARGS__)};        \
    }                                                                                              \
    static_assert(true, "a ';' follows the macro")

#define DEGITX_JSON_DETAIL_FIELD(Type, name) ::degitx::json::field(#name, &Type::name)
#define DEGITX_JSON_DETAIL_ENUMERATOR(Type, name) ::degitx::json::enumerator(Type::name, #name)
