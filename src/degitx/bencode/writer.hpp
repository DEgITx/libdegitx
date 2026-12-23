#pragma once

// Writing bencode: a streaming Writer that appends to a std::string or a byte vector.
//
//   std::vector<std::uint8_t> packet;
//   bencode::Writer w(packet);
//   w.begin_dict();
//   w.key("a");
//   w.begin_dict();
//   w.key("id"); w.value(node_id);                  // std::array<std::uint8_t, 20>
//   w.end_dict();
//   w.key("q"); w.value("ping");
//   w.key("t"); w.value(transaction);
//   w.key("y"); w.value("q");
//   w.end_dict();                                   // d1:ad2:id20:...e1:q4:ping1:t2:aa1:y1:qe
//
// The output is canonical bencode (what BitTorrent hashes) as long as the keys of every
// dictionary are written in ascending byte order, each once: std::map<std::string, T> iterates in
// that order. raw() copies an already encoded value verbatim, such as a Node's raw() bytes.
//
// Misuse (keys out of order or repeated, a value where a key is expected, unbalanced end_*, two
// top-level values) is a debug assertion: the Writer does not validate in release builds.
// A Writer appends to the buffer it was given and must not outlive it. Not thread-safe.

#include <degitx/core/array.hpp>
#include <degitx/core/assert.hpp>

#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ranges>
#include <span>
#include <string_view>
#include <system_error>

namespace degitx::bencode {

// A growable buffer of bytes: std::string, std::vector<std::uint8_t>, std::vector<std::byte>.
template <class B>
concept ByteBuffer =
    std::ranges::contiguous_range<B> && sizeof(std::ranges::range_value_t<B>) == 1 &&
    requires(B& buffer, std::size_t size, std::ranges::range_value_t<B> byte) {
        buffer.resize(size);
        buffer.push_back(byte);
    };

namespace detail {

template <class T>
concept Integer = std::integral<T> && !std::same_as<T, bool> && !std::same_as<T, char> &&
                  !std::same_as<T, wchar_t> && !std::same_as<T, char8_t> &&
                  !std::same_as<T, char16_t> && !std::same_as<T, char32_t>;

} // namespace detail

template <ByteBuffer B>
class Writer {
public:
    explicit Writer(B& out) noexcept : out_(&out) {}
    // Two copies would write into one buffer, each with its own idea of what is open.
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    Writer(Writer&&) noexcept = default;
    Writer& operator=(Writer&&) noexcept = default;
    ~Writer() = default;

    void begin_list() { open(false); }
    void begin_dict() { open(true); }
    void end_list() { close(false); }
    void end_dict() { close(true); }

    // The next key of the open dictionary: greater than the previous one.
    void key(std::string_view name) {
#if DEGITX_ASSERTS_ENABLED
        DEGITX_ASSERT_MSG(!frames_.empty() && frames_.back().dict && frames_.back().want_key,
                          "bencode::Writer: a key outside a dictionary or where a value is due");
        Frame& frame = frames_.back();
        if (frame.has_key) {
            const std::string_view previous(
                reinterpret_cast<const char*>(std::ranges::data(*out_)) + frame.key_offset,
                frame.key_size);
            DEGITX_ASSERT_MSG(previous < name,
                              "bencode::Writer: key \"{}\" after \"{}\", keys must ascend", name,
                              previous);
        }
        frame.want_key = false;
        frame.has_key = true;
        frame.key_size = name.size();
        frame.key_offset = std::ranges::size(*out_) + header_size(name.size());
#endif
        write_string(name.data(), name.size());
    }

    template <detail::Integer I>
    void value(I number) {
        before_value();
        std::array<char, 24> text{};
        text[0] = 'i';
        const std::to_chars_result result =
            std::to_chars(text.data() + 1, text.data() + text.size() - 1, number);
        DEGITX_ASSERT(result.ec == std::errc());
        *result.ptr = 'e';
        append(text.data(), static_cast<std::size_t>(result.ptr + 1 - text.data()));
    }

    // A string: any bytes.
    void value(std::string_view bytes) {
        before_value();
        write_string(bytes.data(), bytes.size());
    }
    void value(const char* text) { value(std::string_view(text)); }
    void value(std::span<const std::byte> bytes) {
        before_value();
        write_string(bytes.data(), bytes.size());
    }
    void value(std::span<const std::uint8_t> bytes) {
        before_value();
        write_string(bytes.data(), bytes.size());
    }

    // One complete encoded value, copied as it is.
    void raw(std::span<const std::byte> encoded) {
        before_value();
        append(encoded.data(), encoded.size());
    }

    // Whether one complete top-level value has been written.
    [[nodiscard]] bool complete() const noexcept { return done_ && depth_ == 0; }

private:
    void before_value() {
#if DEGITX_ASSERTS_ENABLED
        if (frames_.empty()) {
            DEGITX_ASSERT_MSG(!done_, "bencode::Writer: a second top-level value");
        } else if (frames_.back().dict) {
            DEGITX_ASSERT_MSG(!frames_.back().want_key,
                              "bencode::Writer: a value where a key is expected");
            frames_.back().want_key = true;
        }
#endif
        if (depth_ == 0) {
            done_ = true;
        }
    }

    void open(bool dict) {
        before_value();
        put(dict ? 'd' : 'l');
        ++depth_;
#if DEGITX_ASSERTS_ENABLED
        frames_.push_back({.dict = dict, .want_key = dict});
#endif
    }

    void close([[maybe_unused]] bool dict) {
#if DEGITX_ASSERTS_ENABLED
        DEGITX_ASSERT_MSG(!frames_.empty() && frames_.back().dict == dict,
                          "bencode::Writer: end_{}() does not match the open container",
                          dict ? "dict" : "list");
        DEGITX_ASSERT_MSG(!dict || frames_.back().want_key,
                          "bencode::Writer: a key without a value");
        frames_.pop_back();
#endif
        DEGITX_ASSERT(depth_ > 0);
        --depth_;
        put('e');
    }

    // Digits of a string's length and the ':' after them.
    static std::size_t header_size(std::size_t size) noexcept {
        std::size_t digits = 1;
        for (; size >= 10; size /= 10) {
            ++digits;
        }
        return digits + 1;
    }

    // "<length>:<bytes>", the buffer grown once.
    void write_string(const void* bytes, std::size_t size) {
        const std::size_t header = header_size(size);
        char* const target = grow(header + size);
        char* digit = target + header - 1;
        *digit = ':';
        std::size_t rest = size;
        do {
            *--digit = static_cast<char>('0' + (rest % 10));
            rest /= 10;
        } while (rest != 0);
        if (size != 0) {
            std::memcpy(target + header, bytes, size);
        }
    }

    void put(char c) { out_->push_back(static_cast<std::ranges::range_value_t<B>>(c)); }

    void append(const void* bytes, std::size_t size) {
        if (size != 0) {
            std::memcpy(grow(size), bytes, size);
        }
    }

    // Makes room for `size` more bytes at the end and returns where they start. (A vector's
    // insert() at the end is slower with MSVC than resize() and a copy over the zeros.)
    char* grow(std::size_t size) {
        const std::size_t old = std::ranges::size(*out_);
        out_->resize(old + size);
        return reinterpret_cast<char*>(std::ranges::data(*out_)) + old;
    }

#if DEGITX_ASSERTS_ENABLED
    struct Frame {
        bool dict = false;
        bool want_key = false; // a dictionary waiting for a key or its end
        bool has_key = false;
        std::size_t key_offset = 0; // the previous key's bytes in the output
        std::size_t key_size = 0;
    };
    Array<Frame, 16> frames_;
#endif
    B* out_;
    std::size_t depth_ = 0;
    bool done_ = false;
};

} // namespace degitx::bencode
