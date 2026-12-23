#pragma once

// degitx::Error: the single error type of the library (ARCHITECTURE §6.1).
//
// An Error is 16 bytes (12 on 32-bit targets): a portable category (Errc), the domain of an
// optional native code (errno, Win32, OpenSSL, SQLite, ...), that native code, and an optional
// immutable, ref-counted chain of context strings. Creating an Error without text or with a string
// literal does not allocate; copying one bumps a reference count at most; adding context is O(1).
//
// Errors are values: compare them with `error == Errc::not_found` (category) or `==` between
// errors (category, domain and native code; the text is not compared).
//
// Thread-safety: an Error may be copied, read and destroyed concurrently from several threads
// (the chain is immutable and its reference count is atomic).

#include <degitx/core/compiler.hpp>
#include <degitx/core/export.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace degitx {

// Portable error categories. Callers branch on these; the native code is for diagnostics.
enum class Errc : std::uint8_t {
    unknown,               // no better category (unmapped native code)
    invalid_argument,      // the caller passed a value the operation cannot accept
    out_of_range,          // a value or index lies outside its permitted range
    not_found,             // file, key, host, ... does not exist
    already_exists,        // the target exists and the operation requires it not to
    permission_denied,     // the OS or a peer refused access
    unsupported,           // not available on this platform or in this build
    invalid_state,         // not allowed in the object's current state
    parse_error,           // malformed input data
    protocol_error,        // a peer violated a protocol
    data_corrupted,        // stored or received data failed an integrity check
    limit_exceeded,        // a configured limit (size, depth, count) was hit
    resource_exhausted,    // memory, disk, file descriptors, quota, ...
    busy,                  // the resource is in use (locked file, busy database)
    io_error,              // a lower-level I/O failure without a better category
    connection_refused,    // the remote end actively refused the connection
    connection_reset,      // the connection was reset or the pipe broken by the peer
    connection_aborted,    // the connection was aborted locally
    not_connected,         // the socket is not connected
    address_in_use,        // the local address is already bound
    address_not_available, // the local address cannot be assigned
    network_unreachable,   // no route to the network
    host_unreachable,      // no route to the host
    closed,                // the object or the stream has been closed
    timed_out,             // a deadline expired
    cancelled,             // the operation was cancelled
    internal,              // a bug or an unexpected condition inside the library
};

// The meaning of Error::native_code().
enum class ErrorDomain : std::uint8_t {
    none,    // no native code
    posix,   // errno values (also produced by the C runtime on Windows)
    win32,   // GetLastError() / WSAGetLastError() values
    openssl, // ERR_get_error() (low 32 bits)
    sqlite,  // SQLite extended result codes
    zlib,    // zlib return codes
};

// Stable lowercase descriptions: "not found", "timed out", ...
[[nodiscard]] DEGITX_API std::string_view to_string(Errc code) noexcept;
[[nodiscard]] DEGITX_API std::string_view to_string(ErrorDomain domain) noexcept;

// Category of an errno value (for ErrorDomain::posix).
[[nodiscard]] DEGITX_API Errc errc_from_errno(int error) noexcept;
// Category of a Win32 or WinSock error code. Win32 codes only occur on Windows; elsewhere
// this returns Errc::unknown.
[[nodiscard]] DEGITX_API Errc errc_from_win32(std::uint32_t error) noexcept;

// Text that needs no copy because it is there for the whole run: a string literal or another array
// with static storage. Made at compile time only, like std::format_string, so a local buffer is a
// compile error rather than a dangling pointer. Take one as a parameter to pass a literal on to an
// Error: Error fail(StaticText what).
//
// The one way to outlive the text is to keep it past the unloading of the shared library it is in.
class StaticText {
public:
    template <std::size_t N>
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): takes literals
    consteval StaticText(const char (&text)[N]) : text_(&text[0]) {
        if (text[N - 1] != '\0') {
            must_end_with_nul();
        }
    }

    [[nodiscard]] constexpr const char* c_str() const noexcept { return text_; }

private:
    // Not constexpr, so that a call stops the compilation.
    static void must_end_with_nul();

    const char* text_;
};

namespace detail {

// One immutable link of an error's context chain. Ref-counted manually (not shared_ptr) to keep
// Error at 16 bytes.
class ErrorContext;

DEGITX_API void retain(const ErrorContext* node) noexcept;
DEGITX_API void release(const ErrorContext* node) noexcept;

// What Error takes as a StaticText or not at all: the array may be a local one.
template <class Text>
inline constexpr bool kIsConstArray = std::is_array_v<std::remove_reference_t<Text>> &&
                                      std::is_const_v<std::remove_reference_t<Text>>;

} // namespace detail

class Error {
public:
    // A bare category, e.g. Error{Errc::timed_out}. Does not allocate.
    constexpr explicit Error(Errc code) noexcept : head_(pack(code, ErrorDomain::none)) {}

    // A category with a description of this particular failure, which replaces the generic category
    // text in message(). A literal, e.g. Error{Errc::parse_error, "unexpected end"}, is kept by
    // pointer: nothing is allocated.
    constexpr Error(Errc code, StaticText description) noexcept
        : head_(pack(code, ErrorDomain::none)), text_(description.c_str()) {}
    // Any other string, e.g. std::format("unexpected '{}' at {}", c, offset), is copied. Allocates.
    template <class Text>
        requires std::convertible_to<Text, std::string_view> && (!detail::kIsConstArray<Text>)
    Error(Errc code, Text&& description)
        : Error(code, CopyText{}, static_cast<std::string_view>(std::forward<Text>(description))) {}

    // A native error code. Does not allocate; the OS text is looked up by message().
    constexpr Error(Errc code, ErrorDomain domain, std::int32_t native_code) noexcept
        : head_(pack(code, domain)), native_(native_code) {}

    constexpr Error(const Error& other) noexcept
        : head_(other.head_), native_(other.native_), text_(other.text_) {
        if (has_chain()) {
            detail::retain(chain());
        }
    }
    // The moved-from error keeps its category and loses its text.
    constexpr Error(Error&& other) noexcept
        : head_(other.head_), native_(other.native_), text_(std::exchange(other.text_, nullptr)) {}
    constexpr Error& operator=(const Error& other) noexcept {
        Error copy{other};
        return *this = std::move(copy);
    }
    constexpr Error& operator=(Error&& other) noexcept {
        if (this != &other) {
            if (has_chain()) {
                detail::release(chain());
            }
            head_ = other.head_;
            native_ = other.native_;
            text_ = std::exchange(other.text_, nullptr);
        }
        return *this;
    }
    constexpr ~Error() {
        if (has_chain()) {
            detail::release(chain());
        }
    }

    // errno value, categorized with errc_from_errno().
    [[nodiscard]] DEGITX_API static Error from_errno(int error) noexcept;
    // GetLastError() / WSAGetLastError() value, categorized with errc_from_win32().
    [[nodiscard]] DEGITX_API static Error from_win32(std::uint32_t error) noexcept;

    [[nodiscard]] constexpr Errc code() const noexcept { return static_cast<Errc>(head_ & 0xffU); }
    [[nodiscard]] constexpr ErrorDomain domain() const noexcept {
        return static_cast<ErrorDomain>((head_ >> 8) & 0xffU);
    }
    // 0 when domain() is ErrorDomain::none.
    [[nodiscard]] constexpr std::int32_t native_code() const noexcept { return native_; }

    // Prepends "what: " to the message, e.g. what = "reading config 'x.jsonc'". O(1), allocates
    // one node; the rvalue overload reuses this error's chain without copying it.
    [[nodiscard]] DEGITX_API Error with_context(std::string_view what) &&;
    [[nodiscard]] DEGITX_API Error with_context(std::string_view what) const&;

    template <class... Args>
        requires(sizeof...(Args) > 0)
    [[nodiscard]] Error with_context(std::format_string<Args...> format, Args&&... args) && {
        return std::move(*this).with_context(
            std::string_view{std::format(format, std::forward<Args>(args)...)});
    }
    template <class... Args>
        requires(sizeof...(Args) > 0)
    [[nodiscard]] Error with_context(std::format_string<Args...> format, Args&&... args) const& {
        return Error{*this}.with_context(format, std::forward<Args>(args)...);
    }

    // The full human-readable text, outermost context first:
    //   "loading config: open 'x.jsonc': No such file or directory (posix 2)"
    // The innermost part is the description, else the native code's text, else to_string(code).
    [[nodiscard]] DEGITX_API std::string message() const;

    friend constexpr bool operator==(const Error& a, const Error& b) noexcept {
        return ((a.head_ ^ b.head_) & ~kChain) == 0 && a.native_ == b.native_;
    }
    friend constexpr bool operator==(const Error& error, Errc code) noexcept {
        return error.code() == code;
    }

private:
    struct CopyText {};
    DEGITX_API Error(Errc code, CopyText /*tag*/, std::string_view description);

    // In head_ above the code and the domain: text_ is the address of a chain.
    static constexpr std::uint32_t kChain = 1U << 16;

    [[nodiscard]] static constexpr std::uint32_t pack(Errc code, ErrorDomain domain) noexcept {
        return static_cast<std::uint32_t>(code) | (static_cast<std::uint32_t>(domain) << 8);
    }
    [[nodiscard]] constexpr bool has_chain() const noexcept {
        return text_ != nullptr && (head_ & kChain) != 0; // text_ is null after a move
    }
    // The head of the chain, one reference to which is this error's. Requires has_chain(). Never
    // part of a constant expression: a chain is on the heap.
    [[nodiscard]] const detail::ErrorContext* chain() const noexcept {
        return reinterpret_cast<const detail::ErrorContext*>(text_);
    }
    // Takes over a reference to `chain`; there is none yet.
    void adopt_chain(const detail::ErrorContext* chain) noexcept {
        text_ = reinterpret_cast<const char*>(chain);
        head_ |= kChain;
    }

    // Errors move through every level of a failing call, so a move is three loads and four stores
    // and asks nothing: the code, the domain and the flag are one word (as separate bytes a move
    // took twice as long under MSVC), and one pointer serves both kinds of text.
    std::uint32_t head_;
    std::int32_t native_ = 0;
    const char* text_ = nullptr; // a literal, a chain (kChain) or null
};

static_assert(sizeof(Error) == 8 + sizeof(void*)); // 16 bytes on 64-bit targets

} // namespace degitx

// format() is a template over the context, as the standard's Formatter requirements expect:
// libc++ (NDK r28) checks formattability with a context other than std::format_context and
// rejects a formatter that accepts only std::format_context.
template <>
struct std::formatter<degitx::Error> : std::formatter<std::string_view> {
    template <class FormatContext>
    auto format(const degitx::Error& error, FormatContext& context) const {
        return std::formatter<std::string_view>::format(error.message(), context);
    }
};

template <>
struct std::formatter<degitx::Errc> : std::formatter<std::string_view> {
    template <class FormatContext>
    auto format(degitx::Errc code, FormatContext& context) const {
        return std::formatter<std::string_view>::format(degitx::to_string(code), context);
    }
};
