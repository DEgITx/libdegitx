#pragma once

// Writing JSON text: a streaming Writer, and write() for a whole Value.
//
//   std::string out;
//   json::Writer w(out);
//   w.begin_object();
//   w.key("id");   w.value(42);
//   w.key("tags"); w.begin_array(); w.value("a"); w.value("b"); w.end_array();
//   w.end_object();                                  // {"id":42,"tags":["a","b"]}
//
//   std::string text = json::write(doc, {.indent = 2});
//   log("reply: {}", doc);                         // std::format: compact JSON
//
// Output is always valid JSON:
//   - strings are escaped ('"', '\\', control characters); with validate_utf8 (default) invalid
//     UTF-8 is replaced by U+FFFD per maximal subpart, so output stays valid UTF-8;
//   - floating-point numbers use the shortest representation that reads back to the same value
//     of their type (0.1F is 0.1, not 0.10000000149011612), with ".0" added to integral values
//     so they read back as doubles; NaN and infinities, which JSON
//     cannot represent, are written as null (as JavaScript's JSON.stringify does);
//   - pretty output (indent > 0) puts each member and element on its own line, like
//     JSON.stringify(value, null, indent); empty containers stay "{}" / "[]".
//
// Misuse of the streaming API (a value where a key is expected, unbalanced end_*, two top-level
// values) is a debug assertion: the Writer does not validate structure in release builds.
// A Writer appends to the string it was given and must not outlive it. Not thread-safe.

#include <degitx/core/array.hpp>
#include <degitx/core/export.hpp>
#include <degitx/json/value.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace degitx::json {

struct WriteOptions {
    // Spaces per nesting level; 0 writes compact JSON on one line.
    unsigned indent = 0;
    // Escape every non-ASCII character as \uXXXX, for ASCII-only channels.
    bool escape_unicode = false;
    // Replace invalid UTF-8 in strings with U+FFFD. Turn off only for text known to be valid
    // (e.g. strings that came from json::parse): it is then copied without checking.
    bool validate_utf8 = true;
};

class Writer {
public:
    explicit Writer(std::string& out, const WriteOptions& options = {}) noexcept
        : out_(&out), options_(options) {}

    DEGITX_API void begin_object();
    DEGITX_API void end_object();
    DEGITX_API void begin_array();
    DEGITX_API void end_array();
    DEGITX_API void key(std::string_view name);

    DEGITX_API void null();
    template <std::same_as<bool> B>
    void value(B b) {
        before_value();
        out_->append(b ? "true" : "false");
    }
    template <detail::NumberInteger I>
    void value(I number) {
        if constexpr (std::is_signed_v<I>) {
            write_int64(number);
        } else {
            write_uint64(number);
        }
    }
    template <std::floating_point F>
    void value(F number) {
        if constexpr (std::same_as<F, float>) {
            write_float(number);
        } else {
            write_double(static_cast<double>(number));
        }
    }
    DEGITX_API void value(std::string_view text);
    void value(const char* text) { value(std::string_view(text)); }
    template <detail::StringLike S>
    void value(const S& text) {
        value(std::string_view(text));
    }
    // A whole document or subtree.
    DEGITX_API void value(const Value& node);

    // Whether one complete top-level value has been written.
    [[nodiscard]] bool complete() const noexcept { return done_ && open_.empty(); }

private:
    struct Frame {
        bool object;
        bool empty;
    };

    DEGITX_API void before_value();
    DEGITX_API void open(bool object);
    DEGITX_API void close(bool object);
    DEGITX_API void newline_and_indent();
    DEGITX_API void write_int64(std::int64_t number);
    DEGITX_API void write_uint64(std::uint64_t number);
    DEGITX_API void write_float(float number);
    DEGITX_API void write_double(double number);

    std::string* out_;
    WriteOptions options_;
    degitx::Array<Frame, 32> open_;
    bool after_key_ = false;
    bool done_ = false;
};

// Appends `text` as a JSON string literal (with quotes) to `out`.
DEGITX_API void append_string(std::string& out, std::string_view text,
                              const WriteOptions& options = {});

// The JSON text of `value`.
[[nodiscard]] DEGITX_API std::string write(const Value& value, const WriteOptions& options = {});
// Appends the JSON text of `value` to `out`.
DEGITX_API void write(std::string& out, const Value& value, const WriteOptions& options = {});

} // namespace degitx::json

// std::format("{}", value): compact JSON. The standard string format spec applies to the whole
// text ("{:>40}"); json::write gives pretty output.
template <>
struct std::formatter<degitx::json::Value> : std::formatter<std::string_view> {
    template <class FormatContext>
    auto format(const degitx::json::Value& value, FormatContext& context) const {
        return std::formatter<std::string_view>::format(degitx::json::write(value), context);
    }
};
