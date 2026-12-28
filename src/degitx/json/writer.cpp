#include <degitx/core/assert.hpp>
#include <degitx/core/endian.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/json/writer.hpp>

#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <system_error>

namespace degitx::json {
namespace {

constexpr std::uint64_t kOnes = 0x0101010101010101ULL;
constexpr std::uint64_t kHighBits = 0x8080808080808080ULL;

constexpr bool has_zero_byte(std::uint64_t word) noexcept {
    return ((word - kOnes) & ~word & kHighBits) != 0;
}

// Whether any byte of `word` needs attention: '"', '\\', a control character or non-ASCII.
constexpr bool needs_escape_check(std::uint64_t word) noexcept {
    return has_zero_byte(word ^ (kOnes * '"')) || has_zero_byte(word ^ (kOnes * '\\')) ||
           ((word - kOnes * 0x20) & ~word & kHighBits) != 0 || (word & kHighBits) != 0;
}

constexpr std::string_view kHexDigits = "0123456789abcdef";

// "00" "01" ... "99": the digits of n at 2n.
constexpr std::string_view kDigitPairs = "00010203040506070809101112131415161718192021222324"
                                         "25262728293031323334353637383940414243444546474849"
                                         "50515253545556575859606162636465666768697071727374"
                                         "75767778798081828384858687888990919293949596979899";

void put_two_digits(char* out, std::uint32_t value) noexcept {
    std::memcpy(out, kDigitPairs.data() + (std::size_t{value} * 2), 2);
}

// The decimal digits of `value` written backwards to end just before `end`; returns the first.
// Eight digits at a time with one 64-bit division, each group as four independent pairs, so
// the chain of dependent divisions is three long at most (std::to_chars makes one per digit).
char* write_decimal(char* end, std::uint64_t value) noexcept {
    while (value >= 100'000'000) {
        const auto group = static_cast<std::uint32_t>(value % 100'000'000);
        value /= 100'000'000;
        end -= 8;
        const std::uint32_t high = group / 10'000;
        const std::uint32_t low = group % 10'000;
        put_two_digits(end, high / 100);
        put_two_digits(end + 2, high % 100);
        put_two_digits(end + 4, low / 100);
        put_two_digits(end + 6, low % 100);
    }
    auto rest = static_cast<std::uint32_t>(value);
    while (rest >= 100) {
        end -= 2;
        put_two_digits(end, rest % 100);
        rest /= 100;
    }
    if (rest >= 10) {
        end -= 2;
        put_two_digits(end, rest);
    } else {
        *--end = static_cast<char>('0' + rest);
    }
    return end;
}

void append_u_escape(std::string& out, std::uint32_t unit) {
    const std::array<char, 6> escape = {
        '\\',
        'u',
        kHexDigits[(unit >> 12U) & 0xFU],
        kHexDigits[(unit >> 8U) & 0xFU],
        kHexDigits[(unit >> 4U) & 0xFU],
        kHexDigits[unit & 0xFU],
    };
    out.append(escape.data(), escape.size());
}

void append_code_point_escaped(std::string& out, char32_t code_point) {
    if (code_point < 0x10000) {
        append_u_escape(out, static_cast<std::uint32_t>(code_point));
        return;
    }
    const std::uint32_t value = static_cast<std::uint32_t>(code_point) - 0x10000;
    append_u_escape(out, 0xD800 + (value >> 10U));
    append_u_escape(out, 0xDC00 + (value & 0x3FFU));
}

// The shortest text that reads back as `number`.
template <class F>
void append_floating(std::string& out, F number) {
    if (!std::isfinite(number)) {
        out.append("null");
        return;
    }
    std::array<char, 32> buffer{};
    const std::to_chars_result result =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), number);
    DEGITX_ASSERT(result.ec == std::errc{});
    const std::string_view text(buffer.data(),
                                static_cast<std::size_t>(result.ptr - buffer.data()));
    out.append(text);
    if (text.find_first_of(".e") == std::string_view::npos) {
        out.append(".0"); // keep it a double when read back
    }
}

} // namespace

void append_string(std::string& out, std::string_view text, const WriteOptions& options) {
    const bool check_non_ascii = options.validate_utf8 || options.escape_unicode;
    out.push_back('"');
    const char* const data = text.data();
    const std::size_t size = text.size();
    std::size_t run = 0; // start of the bytes not yet copied
    std::size_t i = 0;
    while (i < size) {
        // Skip eight plain ASCII bytes at a time.
        if (size - i >= 8 && !needs_escape_check(read_le<std::uint64_t>(data + i))) {
            i += 8;
            continue;
        }
        const auto c = static_cast<unsigned char>(data[i]);
        if (c >= 0x20 && c != '"' && c != '\\' && c < 0x80) {
            ++i;
            continue;
        }
        if (c >= 0x80) {
            if (!check_non_ascii) {
                ++i;
                continue;
            }
            const Utf8Decoded decoded = utf8_decode(text.substr(i));
            if (decoded.valid && !options.escape_unicode) {
                i += decoded.size;
                continue;
            }
            out.append(data + run, i - run);
            if (options.escape_unicode) {
                append_code_point_escaped(out, decoded.valid ? decoded.code_point
                                                             : kReplacementCharacter);
            } else {
                utf8_append(out, kReplacementCharacter);
            }
            i += decoded.size;
            run = i;
            continue;
        }
        out.append(data + run, i - run);
        switch (c) {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\b':
            out.append("\\b");
            break;
        case '\f':
            out.append("\\f");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
            append_u_escape(out, c);
            break;
        }
        ++i;
        run = i;
    }
    out.append(data + run, size - run);
    out.push_back('"');
}

// --- Writer --------------------------------------------------------------------------------------

void Writer::newline_and_indent() {
    out_->push_back('\n');
    out_->append(open_.size() * options_.indent, ' ');
}

void Writer::before_value() {
    if (open_.empty()) {
        DEGITX_ASSERT_MSG(!done_, "json::Writer: a second top-level value");
        done_ = true;
        return;
    }
    Frame& frame = open_.back();
    if (frame.object) {
        DEGITX_ASSERT_MSG(after_key_, "json::Writer: a value in an object needs a key first");
        after_key_ = false;
        return;
    }
    if (!frame.empty) {
        out_->push_back(',');
    }
    frame.empty = false;
    if (options_.indent != 0) {
        newline_and_indent();
    }
}

void Writer::key(std::string_view name) {
    DEGITX_ASSERT_MSG(!open_.empty() && open_.back().object && !after_key_,
                      "json::Writer: a key outside an object or twice in a row");
    Frame& frame = open_.back();
    if (!frame.empty) {
        out_->push_back(',');
    }
    frame.empty = false;
    if (options_.indent != 0) {
        newline_and_indent();
    }
    append_string(*out_, name, options_);
    out_->push_back(':');
    if (options_.indent != 0) {
        out_->push_back(' ');
    }
    after_key_ = true;
}

void Writer::open(bool object) {
    before_value();
    out_->push_back(object ? '{' : '[');
    open_.push_back(Frame{.object = object, .empty = true});
}

void Writer::close(bool object) {
    DEGITX_ASSERT_MSG(!open_.empty() && open_.back().object == object && !after_key_,
                      "json::Writer: unbalanced end_object / end_array");
    const bool empty = open_.back().empty;
    open_.pop_back();
    if (options_.indent != 0 && !empty) {
        newline_and_indent();
    }
    out_->push_back(object ? '}' : ']');
}

void Writer::begin_object() {
    open(true);
}

void Writer::end_object() {
    close(true);
}

void Writer::begin_array() {
    open(false);
}

void Writer::end_array() {
    close(false);
}

void Writer::null() {
    before_value();
    out_->append("null");
}

void Writer::value(std::string_view text) {
    before_value();
    append_string(*out_, text, options_);
}

void Writer::write_int64(std::int64_t number) {
    before_value();
    std::array<char, 20> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init): written below
    char* const end = buffer.data() + buffer.size();
    // The magnitude in unsigned arithmetic: -INT64_MIN does not fit int64_t.
    const auto bits = static_cast<std::uint64_t>(number);
    char* first = write_decimal(end, number < 0 ? 0 - bits : bits);
    if (number < 0) {
        *--first = '-';
    }
    out_->append(first, static_cast<std::size_t>(end - first));
}

void Writer::write_uint64(std::uint64_t number) {
    before_value();
    std::array<char, 20> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init): written below
    char* const end = buffer.data() + buffer.size();
    const char* first = write_decimal(end, number);
    out_->append(first, static_cast<std::size_t>(end - first));
}

void Writer::write_float(float number) {
    // Readers convert the text to a double and that to a float. Rounding twice gives the same float
    // for the shortest text of every float but this one (all of them were tried): 7.038531e-26 is
    // the double halfway to the next float. The digits of the double have no such problem.
    constexpr float kRoundsTwice = 0x1.5C87FAp-84F;
    before_value();
    if (std::abs(number) == kRoundsTwice) {
        append_floating(*out_, static_cast<double>(number));
    } else {
        append_floating(*out_, number);
    }
}

void Writer::write_double(double number) {
    before_value();
    append_floating(*out_, number);
}

void Writer::value(const Value& node) {
    switch (node.kind()) {
    case Kind::null:
        null();
        break;
    case Kind::boolean:
        value(node.as_bool());
        break;
    case Kind::int64:
        write_int64(node.as_int64());
        break;
    case Kind::uint64:
        write_uint64(node.as_uint64());
        break;
    case Kind::float64:
        write_double(node.as_double());
        break;
    case Kind::string:
        value(std::string_view(node.as_string()));
        break;
    case Kind::array:
        begin_array();
        for (const Value& element : node.as_array()) {
            value(element);
        }
        end_array();
        break;
    case Kind::object:
        begin_object();
        for (const Member& member : node.as_object()) {
            key(member.key());
            value(member.value());
        }
        end_object();
        break;
    }
}

std::string write(const Value& value, const WriteOptions& options) {
    std::string out;
    write(out, value, options);
    return out;
}

void write(std::string& out, const Value& value, const WriteOptions& options) {
    Writer writer(out, options);
    writer.value(value);
}

} // namespace degitx::json
