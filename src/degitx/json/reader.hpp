#pragma once

// Streaming (SAX) JSON parser: the single parsing core of degitx::json. The DOM parser
// (parse.hpp) and struct binding are handlers on top of it.
//
//   struct Counter {
//       std::size_t strings = 0;
//       bool on_string(std::string_view) { ++strings; return true; }
//       ... // every member of json::Handler
//   };
//   Counter counter;
//   DEGITX_TRY(json::parse_sax(text, counter));
//
// Grammar: RFC 8259, strictly. The input must be UTF-8 (strings are validated; invalid
// sequences are errors); no BOM; no leading zeros, NaN, Infinity, single quotes or control
// characters in strings; \u escapes must form valid surrogate pairs. ParseOptions relaxes
// exactly two things on request: comments and trailing commas (JSONC, as in VS Code settings).
//
// Numbers: an integer that fits int64_t is reported with on_int64, a larger one that fits
// uint64_t with on_uint64; anything else (fraction, exponent, or beyond uint64_t) with
// on_double, converted with correct rounding. A finite literal beyond the range of double
// (1e400) is an error; one below it rounds to (signed) zero.
//
// Strings and keys are passed as std::string_view with escapes decoded. A view points into the
// input when the string has no escapes, otherwise into a buffer of the parser; either way it is
// valid only during the callback.
//
// Errors: Errc::parse_error with "line L, column C: <what>" (1-based, columns in bytes);
// Errc::limit_exceeded for max_depth / max_size. A handler stops parsing by returning false:
// the result is then Errc::cancelled, or Errc::parse_error with the handler's stop_reason() when
// it has that member (used for semantic errors such as duplicate keys).
//
// The parser does not recurse: nesting depth costs one byte per level, and max_depth bounds it.
// Thread-safety: parse_sax uses only its arguments.

#include <degitx/core/array.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace degitx::json {

// What the DOM parser (json::parse) does with a repeated object key. parse_sax reports every
// key and ignores this.
enum class DuplicateKeys : std::uint8_t {
    error,      // the document is rejected (default: ambiguous input is not guessed at)
    keep_first, // later duplicates are parsed and dropped
    keep_last,  // a later duplicate replaces the value, as in JavaScript's JSON.parse
};

struct ParseOptions {
    // Maximum nesting of arrays and objects; the document's top-level value counts as level 1.
    std::size_t max_depth = 512;
    // Maximum input size in bytes.
    std::size_t max_size = (std::numeric_limits<std::size_t>::max)();
    // `// line` and `/* block */` comments wherever whitespace is allowed.
    bool allow_comments = false;
    // One trailing comma before `]` or `}`.
    bool allow_trailing_commas = false;
    DuplicateKeys duplicate_keys = DuplicateKeys::error;

    // JSON with comments and trailing commas, for configuration files.
    [[nodiscard]] static constexpr ParseOptions jsonc() noexcept {
        ParseOptions options;
        options.allow_comments = true;
        options.allow_trailing_commas = true;
        return options;
    }
};

// Receives parse events in document order. Every member returns true to continue or false to
// stop. Object members arrive as on_key followed by the events of the value.
template <class H>
concept Handler =
    requires(H& handler, bool b, std::int64_t i, std::uint64_t u, double d, std::string_view s) {
        { handler.on_null() } -> std::same_as<bool>;
        { handler.on_bool(b) } -> std::same_as<bool>;
        { handler.on_int64(i) } -> std::same_as<bool>;
        { handler.on_uint64(u) } -> std::same_as<bool>; // only for values above INT64_MAX
        { handler.on_double(d) } -> std::same_as<bool>;
        { handler.on_string(s) } -> std::same_as<bool>;
        { handler.on_key(s) } -> std::same_as<bool>;
        { handler.on_begin_object() } -> std::same_as<bool>;
        { handler.on_end_object() } -> std::same_as<bool>;
        { handler.on_begin_array() } -> std::same_as<bool>;
        { handler.on_end_array() } -> std::same_as<bool>;
    };

namespace detail {

// The non-template half of the parser: scanning, string decoding, numbers, errors.
class Scanner {
public:
    DEGITX_API Scanner(std::string_view text, const ParseOptions& options) noexcept;

    [[nodiscard]] bool at_end() const noexcept { return p_ == end_; }
    // Remembers the start of the current token, where handler errors are reported.
    void mark() noexcept { token_ = p_; }
    [[nodiscard]] char peek() const noexcept { return *p_; } // requires !at_end()
    void advance() noexcept { ++p_; }

    // Skips whitespace (and comments if allowed). False on a malformed comment.
    [[nodiscard]] DEGITX_FORCEINLINE bool skip_space() noexcept {
        while (p_ != end_) {
            const char c = *p_;
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
                ++p_;
            } else if (c == '/' && allow_comments_) {
                if (!skip_comment()) {
                    return false;
                }
            } else {
                break;
            }
        }
        return true;
    }

    // p at '"'. Decodes the string, then string() is it, valid until the next call.
    [[nodiscard]] DEGITX_API bool read_string();
    // The last string read. Kept as two scalars rather than an output std::string_view: MSVC
    // copies a view with one 16-byte load, which stalls right after its two 8-byte stores.
    [[nodiscard]] std::string_view string() const noexcept { return {string_data_, string_size_}; }

    enum class NumberKind : std::uint8_t {
        int64,
        uint64,
        float64
    };
    struct Number {
        NumberKind kind = NumberKind::int64;
        std::int64_t i = 0;
        std::uint64_t u = 0;
        double d = 0;
    };
    // p at '-' or a digit.
    [[nodiscard]] DEGITX_API bool read_number(Number& out) noexcept;

    // p at the first letter of a literal; matches `literal` exactly.
    [[nodiscard]] DEGITX_API bool read_literal(std::string_view literal) noexcept;

    // Records an error at the current position (the first error wins). Returns false.
    DEGITX_API bool fail(const char* what) noexcept;
    DEGITX_API bool fail_limit(const char* what) noexcept;
    DEGITX_API bool fail_at(const char* position, const char* what) noexcept;

    [[nodiscard]] DEGITX_API Error error() const;
    [[nodiscard]] DEGITX_API Error handler_error(std::string_view reason) const;
    [[nodiscard]] DEGITX_API Error cancelled() const;
    [[nodiscard]] DEGITX_API static Error size_error(std::size_t size, std::size_t limit);

private:
    [[nodiscard]] DEGITX_API bool skip_comment() noexcept;
    [[nodiscard]] DEGITX_API bool decode_escapes(const char* start);
    [[nodiscard]] DEGITX_API std::string position_text(const char* position) const;

    const char* begin_;
    const char* p_;
    const char* end_;
    const char* token_;
    bool allow_comments_;
    Errc error_code_ = Errc::parse_error;
    const char* error_what_ = nullptr;
    const char* error_at_ = nullptr;
    const char* string_data_ = nullptr;
    std::size_t string_size_ = 0;
    std::string scratch_; // decoded strings with escapes
};

// Optional handler member: why it stopped, for the error message.
template <class H>
concept HandlerWithStopReason = requires(const H& handler) {
    { handler.stop_reason() } -> std::convertible_to<std::string_view>;
};

} // namespace detail

template <Handler H>
[[nodiscard]] Status parse_sax(std::string_view text, H& handler,
                               const ParseOptions& options = {}) {
    using detail::Scanner;
    Scanner scanner(text, options);
    if (text.size() > options.max_size) {
        return Scanner::size_error(text.size(), options.max_size);
    }

    // Open containers, innermost last: true for an object.
    degitx::Array<bool, 64> open;
    enum class State : std::uint8_t {
        value,
        key,
        after_value,
        done
    };
    State state = State::value;
    bool stopped = false; // a handler returned false

    const auto stop = [&stopped](bool proceed) {
        stopped = !proceed;
        return proceed;
    };

    if (!scanner.skip_space()) {
        return scanner.error();
    }
    while (state != State::done) {
        switch (state) {
        case State::value: {
            if (scanner.at_end()) {
                scanner.fail("expected a value");
                return scanner.error();
            }
            bool ok = true;
            bool container_opened = false;
            scanner.mark();
            switch (scanner.peek()) {
            case '{':
            case '[': {
                const bool object = scanner.peek() == '{';
                if (open.size() >= options.max_depth) {
                    scanner.fail_limit("nesting exceeds the depth limit");
                    return scanner.error();
                }
                if (!stop(object ? handler.on_begin_object() : handler.on_begin_array())) {
                    break;
                }
                scanner.advance();
                open.push_back(object);
                container_opened = true;
                if (!scanner.skip_space()) {
                    return scanner.error();
                }
                const char close = object ? '}' : ']';
                if (!scanner.at_end() && scanner.peek() == close) {
                    scanner.advance();
                    open.pop_back();
                    ok = stop(object ? handler.on_end_object() : handler.on_end_array());
                    container_opened = false;
                } else {
                    state = object ? State::key : State::value;
                }
                break;
            }
            case '"': {
                ok = scanner.read_string();
                if (ok) {
                    ok = stop(handler.on_string(scanner.string()));
                }
                break;
            }
            case 't':
                ok = scanner.read_literal("true") && stop(handler.on_bool(true));
                break;
            case 'f':
                ok = scanner.read_literal("false") && stop(handler.on_bool(false));
                break;
            case 'n':
                ok = scanner.read_literal("null") && stop(handler.on_null());
                break;
            case '-':
            case '0':
            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6':
            case '7':
            case '8':
            case '9': {
                Scanner::Number number;
                ok = scanner.read_number(number);
                if (ok) {
                    switch (number.kind) {
                    case Scanner::NumberKind::int64:
                        ok = stop(handler.on_int64(number.i));
                        break;
                    case Scanner::NumberKind::uint64:
                        ok = stop(handler.on_uint64(number.u));
                        break;
                    case Scanner::NumberKind::float64:
                        ok = stop(handler.on_double(number.d));
                        break;
                    }
                }
                break;
            }
            default:
                ok = scanner.fail("expected a value");
                break;
            }
            if (stopped) {
                break;
            }
            if (!ok) {
                return scanner.error();
            }
            if (!container_opened) {
                state = State::after_value;
            }
            break;
        }
        case State::key: {
            if (scanner.at_end() || scanner.peek() != '"') {
                scanner.fail("expected a member name in double quotes");
                return scanner.error();
            }
            scanner.mark();
            if (!scanner.read_string()) {
                return scanner.error();
            }
            if (!stop(handler.on_key(scanner.string()))) {
                break;
            }
            if (!scanner.skip_space()) {
                return scanner.error();
            }
            if (scanner.at_end() || scanner.peek() != ':') {
                scanner.fail("expected ':' after the member name");
                return scanner.error();
            }
            scanner.advance();
            if (!scanner.skip_space()) {
                return scanner.error();
            }
            state = State::value;
            break;
        }
        case State::after_value: {
            if (!scanner.skip_space()) {
                return scanner.error();
            }
            if (open.empty()) {
                if (!scanner.at_end()) {
                    scanner.fail("unexpected text after the document");
                    return scanner.error();
                }
                state = State::done;
                break;
            }
            const bool object = open.back();
            const char close = object ? '}' : ']';
            if (scanner.at_end()) {
                scanner.fail(object ? "expected ',' or '}'" : "expected ',' or ']'");
                return scanner.error();
            }
            const char c = scanner.peek();
            if (c == ',') {
                scanner.advance();
                if (!scanner.skip_space()) {
                    return scanner.error();
                }
                if (options.allow_trailing_commas && !scanner.at_end() && scanner.peek() == close) {
                    // Handled as the closing bracket on the next round.
                    break;
                }
                state = object ? State::key : State::value;
            } else if (c == close) {
                scanner.mark();
                scanner.advance();
                open.pop_back();
                stop(object ? handler.on_end_object() : handler.on_end_array());
            } else {
                scanner.fail(object ? "expected ',' or '}'" : "expected ',' or ']'");
                return scanner.error();
            }
            break;
        }
        case State::done:
            break;
        }
        if (stopped) {
            if constexpr (detail::HandlerWithStopReason<H>) {
                return scanner.handler_error(handler.stop_reason());
            } else {
                return scanner.cancelled();
            }
        }
    }
    return {};
}

} // namespace degitx::json
