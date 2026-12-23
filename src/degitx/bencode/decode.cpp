#include <degitx/bencode/document.hpp>
#include <degitx/core/array.hpp>
#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace degitx::bencode {

namespace detail {

struct DocumentAccess {
    static std::pmr::vector<Token>& tokens(Document& doc) noexcept { return doc.tokens_; }
    static void set_data(Document& doc, const std::byte* data) noexcept { doc.data_ = data; }
};

namespace {

// Offsets are 32-bit and the end token after the root sits one past the last byte.
constexpr std::size_t kMaxInput = (std::numeric_limits<std::uint32_t>::max)() - 1;
// The largest value above the kind bits of Token::info.
constexpr std::size_t kMaxInfo = (std::numeric_limits<std::uint32_t>::max)() >> kKindBits;

constexpr std::uint32_t kind_of(Type type) noexcept {
    return static_cast<std::uint32_t>(type);
}

constexpr bool is_digit(unsigned char c) noexcept {
    return c >= '0' && c <= '9';
}

// An open list or dictionary around the innermost one (see Decoder::run).
struct Frame {
    std::uint32_t token = 0;
    std::uint32_t last_key = 0;
    bool dict = false;
    bool unsorted = false; // want_key follows from dict once the container's value is complete
};

// One pass over the input. The hot state (cursor, token output, the innermost open container)
// lives in locals of run(): MSVC, which does no type-based alias analysis, would reload members
// after every token written.
class Decoder {
public:
    Decoder(std::span<const std::byte> data, std::pmr::vector<Token>& tokens,
            const DecodeOptions& options) noexcept
        : data_(reinterpret_cast<const unsigned char*>(data.data())),
          size_(data.size()),
          tokens_(&tokens),
          options_(&options),
          max_values_((std::min)(options.max_values, kMaxInfo / 2)) {}

    bool run();
    [[nodiscard]] Error error() const;

private:
    // Past the 'e' of the integer at `p` ('i'), or nullptr.
    DEGITX_FORCEINLINE const unsigned char* scan_integer(const unsigned char* p,
                                                         const unsigned char* end);
    // Past the bytes of the string at `p` (a digit), or nullptr; `header` gets "12:"'s size.
    DEGITX_FORCEINLINE const unsigned char*
    scan_string(const unsigned char* p, const unsigned char* end, std::size_t& header);
    // Room for more tokens than `count`: the new storage.
    Token* grow(std::size_t count);
    bool find_repeated_keys(const Token* tokens, std::uint32_t dict);

    [[nodiscard]] std::uint32_t offset(const unsigned char* at) const noexcept {
        return static_cast<std::uint32_t>(at - data_);
    }

    bool fail(const unsigned char* at, std::string what) {
        error_offset_ = static_cast<std::size_t>(at - data_);
        error_what_ = std::move(what);
        return false;
    }
    bool fail_limit(const unsigned char* at, std::string what) {
        error_code_ = Errc::limit_exceeded;
        return fail(at, std::move(what));
    }

    const unsigned char* data_;
    std::size_t size_;
    std::pmr::vector<Token>* tokens_;
    const DecodeOptions* options_;
    std::size_t max_values_;
    Array<Frame, 32> parents_; // the open containers around the innermost one

    Errc error_code_ = Errc::parse_error;
    std::size_t error_offset_ = 0;
    std::string error_what_;
};

// Writes a token field by field. Assigning a Token(...) temporary makes MSVC build it on the
// stack with two 4-byte stores and copy it with one 8-byte load, which stalls store forwarding.
DEGITX_FORCEINLINE void set(Token& token, std::uint32_t offset, std::uint32_t info) noexcept {
    token.offset = offset;
    token.info = info;
}

// The bytes of a key whose token is `key`, ending at `end`.
std::string_view key_text(const unsigned char* data, const Token& key, std::uint32_t end) noexcept {
    const std::uint32_t begin = key.offset + (key.info >> kKindBits);
    return {reinterpret_cast<const char*>(data) + begin, end - begin};
}

// <0, 0, >0 as a sorts before, equal to, after b (bytes compared unsigned).
int compare_keys(std::string_view a, std::string_view b) noexcept {
    // Keys mostly differ in their first byte (KRPC's "a", "q", "t", "y").
    if (!a.empty() && !b.empty() && a[0] != b[0]) {
        return static_cast<unsigned char>(a[0]) < static_cast<unsigned char>(b[0]) ? -1 : 1;
    }
    return a.compare(b);
}

bool Decoder::run() {
    const unsigned char* p = data_;
    const unsigned char* const end = data_ + size_;
    if (p == end) {
        return fail(p, "empty input");
    }
    // Most inputs need far fewer tokens than bytes (a byte string is one token): enough for a
    // KRPC message at once, doubling beyond. Token's constructor writes nothing, so sizing the
    // vector to its capacity costs nothing.
    if (tokens_->capacity() < (size_ / 8) + 4) {
        tokens_->reserve((size_ / 8) + 4);
    }
    tokens_->resize(tokens_->capacity());
    Token* tokens = tokens_->data();
    std::size_t count = 0;
    std::size_t capacity = tokens_->size();
    std::size_t values = 0;
    const std::size_t max_values = max_values_;
    const std::size_t max_depth = options_->max_depth;

    // The innermost open container, when depth > 0, in separate locals: copying a Frame whole
    // stalls store forwarding the way a Token does.
    std::uint32_t top_token = 0;
    std::uint32_t last_key = 0; // a dictionary's previous key; 0 before the first
    bool dict = false;
    bool want_key = false; // a dictionary waiting for a key or its end, not for a value
    bool unsorted = false; // a key arrived out of order: look for repeats at the end
    std::size_t depth = 0;

    for (;;) {
        if (p == end) {
            return fail(p, "unexpected end of input");
        }
        if (count + 1 >= capacity) [[unlikely]] { // a value and an end token fit
            tokens = grow(count);
            capacity = tokens_->size();
        }
        const unsigned char c = *p;
        if (want_key) {
            if (is_digit(c)) {
                std::size_t header = 0;
                const unsigned char* const after = scan_string(p, end, header);
                if (after == nullptr) {
                    return false;
                }
                if (++values > max_values) {
                    return fail_limit(p, "too many values");
                }
                const auto key = static_cast<std::uint32_t>(count);
                set(tokens[count++], offset(p),
                    kind_of(Type::string) | static_cast<std::uint32_t>(header << kKindBits));
                if (last_key != 0 && !unsorted) {
                    const int order =
                        compare_keys(key_text(data_, tokens[last_key], tokens[last_key + 1].offset),
                                     key_text(data_, tokens[key], offset(after)));
                    if (order == 0) {
                        return fail(p, "repeated key");
                    }
                    unsorted = order > 0;
                }
                last_key = key;
                want_key = false;
                p = after;
                continue;
            }
            if (c != 'e') {
                return fail(p, "expected a string key or 'e'");
            }
        } else if (c == 'i') {
            const unsigned char* const after = scan_integer(p, end);
            if (after == nullptr) {
                return false;
            }
            if (++values > max_values) {
                return fail_limit(p, "too many values");
            }
            set(tokens[count++], offset(p), kind_of(Type::integer));
            p = after;
        } else if (is_digit(c)) {
            std::size_t header = 0;
            const unsigned char* const after = scan_string(p, end, header);
            if (after == nullptr) {
                return false;
            }
            if (++values > max_values) {
                return fail_limit(p, "too many values");
            }
            set(tokens[count++], offset(p),
                kind_of(Type::string) | static_cast<std::uint32_t>(header << kKindBits));
            p = after;
        } else if (c == 'l' || c == 'd') {
            if (depth >= max_depth) {
                return fail_limit(p, std::format("nested deeper than {} levels", max_depth));
            }
            if (++values > max_values) {
                return fail_limit(p, "too many values");
            }
            if (depth != 0) {
                Frame& parent = parents_.emplace_back();
                parent.token = top_token;
                parent.last_key = last_key;
                parent.dict = dict;
                parent.unsorted = unsorted;
            }
            dict = c == 'd';
            top_token = static_cast<std::uint32_t>(count);
            last_key = 0;
            want_key = dict;
            unsorted = false;
            ++depth;
            set(tokens[count++], offset(p), kind_of(dict ? Type::dict : Type::list));
            ++p;
            continue;
        } else if (c != 'e' || depth == 0) {
            return fail(p, std::format("unexpected byte 0x{:02x}", c));
        } else if (dict) {
            return fail(p, "a key without a value"); // waiting for a value, not a key
        }
        if (c == 'e') {
            // The end of the innermost list, or of a dictionary waiting for a key.
            set(tokens[count++], offset(p), kEnd);
            // Values are capped at kMaxInfo / 2 and each adds at most one end token.
            tokens[top_token].info |= static_cast<std::uint32_t>(count - top_token) << kKindBits;
            if (unsorted && !find_repeated_keys(tokens, top_token)) {
                return false;
            }
            if (--depth != 0) {
                const Frame& parent = parents_.back();
                top_token = parent.token;
                last_key = parent.last_key;
                dict = parent.dict;
                unsorted = parent.unsorted;
                parents_.pop_back();
            } else {
                dict = false;
            }
            ++p;
        }
        // A value is complete.
        if (depth == 0) {
            break;
        }
        want_key = dict;
    }
    if (p != end && !options_->allow_trailing_data) {
        return fail(p, "data after the value");
    }
    if (count == capacity) {
        tokens = grow(count);
    }
    set(tokens[count++], offset(p), kEnd);
    tokens_->resize(count);
    return true;
}

Token* Decoder::grow(std::size_t count) {
    tokens_->resize((std::max)(count * 2, std::size_t{16}));
    return tokens_->data();
}

const unsigned char* Decoder::scan_integer(const unsigned char* p, const unsigned char* end) {
    const unsigned char* const start = p;
    ++p;
    const bool negative = p != end && *p == '-';
    if (negative) {
        ++p;
    }
    const unsigned char* const digits = p;
    while (p != end && is_digit(*p)) {
        ++p;
    }
    const auto count = static_cast<std::size_t>(p - digits);
    if (p == end) {
        fail(p, "unexpected end of input");
        return nullptr;
    }
    if (count == 0) {
        fail(p, "expected a digit");
        return nullptr;
    }
    if (*p != 'e') {
        fail(p, "expected 'e' after the integer");
        return nullptr;
    }
    if (*digits == '0' && (count > 1 || negative)) {
        fail(digits, negative ? "negative zero" : "leading zero");
        return nullptr;
    }
    if (count >= 19) {
        // 19 digits may overflow, 20 always do: |INT64_MIN| is 9223372036854775808.
        std::uint64_t magnitude = 0;
        const bool fits = count == 19;
        for (const unsigned char* d = digits; fits && d != p; ++d) {
            // 19 digits cannot wrap a uint64.
            magnitude = magnitude * 10 + static_cast<std::uint64_t>(*d - '0');
        }
        const std::uint64_t max =
            static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) +
            (negative ? 1U : 0U);
        if (!fits || magnitude > max) {
            fail(start, "integer out of the int64 range");
            return nullptr;
        }
    }
    return p + 1;
}

const unsigned char* Decoder::scan_string(const unsigned char* p, const unsigned char* end,
                                          std::size_t& header) {
    const unsigned char* const start = p;
    const auto remaining = static_cast<std::size_t>(end - p);
    std::size_t length = 0;
    while (p != end && is_digit(*p)) {
        // Bounded by the input size, so far from overflow.
        length = length * 10 + static_cast<std::size_t>(*p - '0');
        if (length > remaining) {
            fail(start, "string longer than the input");
            return nullptr;
        }
        ++p;
    }
    if (p == end) {
        fail(p, "unexpected end of input");
        return nullptr;
    }
    if (*p != ':') {
        fail(p, "expected ':' after the string length");
        return nullptr;
    }
    ++p;
    if (length > static_cast<std::size_t>(end - p)) {
        fail(start, "string longer than the input");
        return nullptr;
    }
    header = static_cast<std::size_t>(p - start);
    if (header > kMaxInfo) {
        fail_limit(start, "string length written with too many digits");
        return nullptr;
    }
    return p + length;
}

// The keys of a dictionary whose keys were not in order: sorted once, repeats are neighbours.
bool Decoder::find_repeated_keys(const Token* tokens, std::uint32_t dict) {
    std::vector<std::pair<std::string_view, std::uint32_t>> keys;
    const Token* const last = tokens + dict + (tokens[dict].info >> kKindBits) - 1;
    for (const Token* key = tokens + dict + 1; key != last;) {
        const Token* const value = key + 1;
        keys.emplace_back(key_text(data_, *key, value->offset), key->offset);
        const std::uint32_t kind = value->info & kKindMask;
        key = (kind == kind_of(Type::list) || kind == kind_of(Type::dict))
                  ? value + (value->info >> kKindBits)
                  : value + 1;
    }
    std::ranges::stable_sort(keys, {}, &std::pair<std::string_view, std::uint32_t>::first);
    for (std::size_t i = 1; i < keys.size(); ++i) {
        if (keys[i].first == keys[i - 1].first) {
            return fail(data_ + (std::max)(keys[i].second, keys[i - 1].second), "repeated key");
        }
    }
    return true;
}

Error Decoder::error() const {
    return Error{error_code_,
                 std::format("invalid bencode at offset {}: {}", error_offset_, error_what_)};
}

} // namespace

} // namespace detail

Status decode(std::span<const std::byte> data, Document& doc, const DecodeOptions& options) {
    std::pmr::vector<detail::Token>& tokens = detail::DocumentAccess::tokens(doc);
    tokens.clear();
    detail::DocumentAccess::set_data(doc, data.data());
    const std::size_t limit = (std::min)(options.max_size, detail::kMaxInput);
    if (data.size() > limit) {
        return Error{Errc::limit_exceeded,
                     std::format("bencode input of {} bytes exceeds the limit of {} bytes",
                                 data.size(), limit)};
    }
    detail::Decoder decoder(data, tokens, options);
    if (!decoder.run()) {
        tokens.clear();
        return decoder.error();
    }
    return {};
}

std::int64_t Node::integer_value() const noexcept {
    const auto* p = reinterpret_cast<const unsigned char*>(data_) + token_->offset + 1;
    const bool negative = *p == '-';
    if (negative) {
        ++p;
    }
    std::uint64_t magnitude = 0;
    for (; *p != 'e'; ++p) {
        magnitude = magnitude * 10 + static_cast<std::uint64_t>(*p - '0');
    }
    // Modular conversion (C++20): 2^63 negated is INT64_MIN.
    return static_cast<std::int64_t>(negative ? 0 - magnitude : magnitude);
}

Node Node::find_key(const char* key, std::size_t size) const noexcept {
    const detail::Token* const end = next() - 1;
    for (const detail::Token* t = token_ + 1; t != end;) {
        const std::uint32_t begin = t->offset + (t->info >> detail::kKindBits);
        const Node value(t + 1, data_);
        if ((t + 1)->offset - begin == size &&
            (size == 0 || std::memcmp(data_ + begin, key, size) == 0)) {
            return value;
        }
        t = value.next();
    }
    return {};
}

Node Node::at(std::size_t index) const noexcept {
    for (const Node element : elements()) {
        if (index-- == 0) {
            return element;
        }
    }
    return {};
}

std::size_t Node::size() const noexcept {
    if (token_ == nullptr) {
        return 0;
    }
    switch (static_cast<Type>(kind())) {
    case Type::integer:
        return 0;
    case Type::string:
        return string_value().size();
    case Type::list:
        return static_cast<std::size_t>(std::ranges::distance(elements()));
    case Type::dict:
        return static_cast<std::size_t>(std::ranges::distance(items()));
    }
    DEGITX_UNREACHABLE();
}

void Node::expect(Type type) const {
    static constexpr std::array<std::string_view, 4> kNames = {"an integer", "a string", "a list",
                                                               "a dictionary"};
    DEGITX_CHECK_MSG(token_ != nullptr, "bencode: expected {}, the node is empty",
                     kNames[static_cast<std::size_t>(type)]);
    DEGITX_CHECK_MSG(kind() == static_cast<std::uint32_t>(type),
                     "bencode: expected {}, the node is {}", kNames[static_cast<std::size_t>(type)],
                     kNames[kind()]);
}

} // namespace degitx::bencode
