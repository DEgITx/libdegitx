#pragma once

// Bounds-checked sequential binary I/O for wire formats.
//
//   ByteReader   cursor over read-only bytes; every read either succeeds completely or fails
//                (std::nullopt / false) without moving the cursor. Running out of input is
//                normal parser vocabulary ("need more data"), not an Error.
//   ByteWriter   cursor over a caller-provided fixed buffer, same all-or-nothing rule.
//   append_le / append_be / append_bytes
//                grow a byte container (std::string, std::vector<std::uint8_t>, ...).
//
// Neither cursor owns its memory: the viewed buffer must outlive it.

#include <degitx/core/endian.hpp>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

namespace degitx {

class ByteReader {
public:
    constexpr ByteReader() noexcept = default;
    constexpr explicit ByteReader(std::span<const std::byte> data) noexcept : data_(data) {}
    explicit ByteReader(std::string_view data) noexcept
        : data_(std::as_bytes(std::span{data.data(), data.size()})) {}

    // Bytes consumed so far / still available.
    [[nodiscard]] constexpr std::size_t position() const noexcept { return position_; }
    [[nodiscard]] constexpr std::size_t remaining() const noexcept {
        return data_.size() - position_;
    }
    [[nodiscard]] constexpr bool empty() const noexcept { return remaining() == 0; }
    [[nodiscard]] constexpr std::span<const std::byte> remaining_bytes() const noexcept {
        return data_.subspan(position_);
    }

    template <ByteOrderInteger T>
    [[nodiscard]] std::optional<T> read_le() noexcept {
        if (remaining() < sizeof(T)) {
            return std::nullopt;
        }
        const T value = degitx::read_le<T>(data_.data() + position_);
        position_ += sizeof(T);
        return value;
    }

    template <ByteOrderInteger T>
    [[nodiscard]] std::optional<T> read_be() noexcept {
        if (remaining() < sizeof(T)) {
            return std::nullopt;
        }
        const T value = degitx::read_be<T>(data_.data() + position_);
        position_ += sizeof(T);
        return value;
    }

    // A view of the next `count` bytes (no copy).
    [[nodiscard]] constexpr std::optional<std::span<const std::byte>>
    read_bytes(std::size_t count) noexcept {
        if (remaining() < count) {
            return std::nullopt;
        }
        const std::span<const std::byte> bytes = data_.subspan(position_, count);
        position_ += count;
        return bytes;
    }

    // The next `count` bytes viewed as characters (no copy, no validation).
    [[nodiscard]] std::optional<std::string_view> read_string(std::size_t count) noexcept {
        const std::optional<std::span<const std::byte>> bytes = read_bytes(count);
        if (!bytes) {
            return std::nullopt;
        }
        return std::string_view{reinterpret_cast<const char*>(bytes->data()), bytes->size()};
    }

    [[nodiscard]] constexpr bool skip(std::size_t count) noexcept {
        if (remaining() < count) {
            return false;
        }
        position_ += count;
        return true;
    }

private:
    std::span<const std::byte> data_;
    std::size_t position_ = 0;
};

class ByteWriter {
public:
    constexpr explicit ByteWriter(std::span<std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] constexpr std::size_t position() const noexcept { return position_; }
    [[nodiscard]] constexpr std::size_t remaining() const noexcept {
        return buffer_.size() - position_;
    }
    // The bytes written so far.
    [[nodiscard]] constexpr std::span<std::byte> written() const noexcept {
        return buffer_.first(position_);
    }

    template <ByteOrderInteger T>
    [[nodiscard]] bool write_le(T value) noexcept {
        if (remaining() < sizeof(T)) {
            return false;
        }
        degitx::write_le(buffer_.data() + position_, value);
        position_ += sizeof(T);
        return true;
    }

    template <ByteOrderInteger T>
    [[nodiscard]] bool write_be(T value) noexcept {
        if (remaining() < sizeof(T)) {
            return false;
        }
        degitx::write_be(buffer_.data() + position_, value);
        position_ += sizeof(T);
        return true;
    }

    [[nodiscard]] bool write_bytes(std::span<const std::byte> bytes) noexcept {
        if (remaining() < bytes.size()) {
            return false;
        }
        if (!bytes.empty()) {
            std::memcpy(buffer_.data() + position_, bytes.data(), bytes.size());
        }
        position_ += bytes.size();
        return true;
    }

    [[nodiscard]] bool write_string(std::string_view text) noexcept {
        return write_bytes(std::as_bytes(std::span{text.data(), text.size()}));
    }

private:
    std::span<std::byte> buffer_;
    std::size_t position_ = 0;
};

// A growable sequence of single-byte trivially copyable elements: std::string,
// std::vector<char / unsigned char / std::byte>, Array, ...
template <class C>
concept ByteContainer =
    sizeof(typename C::value_type) == 1 && std::is_trivially_copyable_v<typename C::value_type> &&
    requires(C& c, const typename C::value_type* p) { c.insert(c.end(), p, p); };

namespace detail {

template <ByteContainer C, std::size_t N>
void append_raw(C& out, const void* source) {
    std::array<typename C::value_type, N> bytes{};
    std::memcpy(bytes.data(), source, N);
    out.insert(out.end(), bytes.data(), bytes.data() + N);
}

} // namespace detail

template <ByteOrderInteger T, ByteContainer C>
void append_le(C& out, T value) {
    const T ordered = to_le(value);
    detail::append_raw<C, sizeof(T)>(out, &ordered);
}

template <ByteOrderInteger T, ByteContainer C>
void append_be(C& out, T value) {
    const T ordered = to_be(value);
    detail::append_raw<C, sizeof(T)>(out, &ordered);
}

template <ByteContainer C>
void append_bytes(C& out, std::span<const std::byte> bytes) {
    const auto* first = reinterpret_cast<const typename C::value_type*>(bytes.data());
    out.insert(out.end(), first, first + bytes.size());
}

} // namespace degitx
