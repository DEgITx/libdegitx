#include <degitx/core/error.hpp>
#include <degitx/core/platform/error_platform.hpp>

#include <array>
#include <atomic>
#include <system_error>
#include <utility>

namespace degitx {
namespace {

struct ErrnoEntry {
    std::errc from;
    Errc to;
};

constexpr ErrnoEntry errno_entry(std::errc from, Errc to) {
    return ErrnoEntry{.from = from, .to = to};
}

} // namespace

namespace detail {

class ErrorContext {
public:
    // Takes over a reference to `next`. `literal` is the description of an error without a chain:
    // it stands after this node, and only where there is no `next`.
    ErrorContext(std::string_view text, bool is_description, const ErrorContext* next,
                 const char* literal)
        : text_(text), next_(next), literal_(literal), is_description_(is_description) {}

    [[nodiscard]] std::string_view text() const noexcept { return text_; }
    [[nodiscard]] bool is_description() const noexcept { return is_description_; }
    [[nodiscard]] const ErrorContext* next() const noexcept { return next_; }
    [[nodiscard]] const char* literal() const noexcept { return literal_; }

    void retain() const noexcept { refs_.fetch_add(1, std::memory_order_relaxed); }

    // Returns true when this was the last reference.
    [[nodiscard]] bool release() const noexcept {
        return refs_.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }

private:
    mutable std::atomic<std::uint32_t> refs_{1};
    std::string text_;
    const ErrorContext* next_; // owns one reference
    const char* literal_;
    bool is_description_;
};

void retain(const ErrorContext* node) noexcept {
    node->retain();
}

void release(const ErrorContext* node) noexcept {
    // Iterative, so that destroying a long chain cannot overflow the stack.
    while (node != nullptr && node->release()) {
        const ErrorContext* next = node->next();
        delete node; // NOLINT(cppcoreguidelines-owning-memory): intrusive refcount
        node = next;
    }
}

} // namespace detail

// ---------------------------------------------------------------------------------------------

std::string_view to_string(Errc code) noexcept {
    switch (code) {
    case Errc::unknown:
        return "unknown error";
    case Errc::invalid_argument:
        return "invalid argument";
    case Errc::out_of_range:
        return "out of range";
    case Errc::not_found:
        return "not found";
    case Errc::already_exists:
        return "already exists";
    case Errc::permission_denied:
        return "permission denied";
    case Errc::unsupported:
        return "unsupported";
    case Errc::invalid_state:
        return "invalid state";
    case Errc::parse_error:
        return "parse error";
    case Errc::protocol_error:
        return "protocol error";
    case Errc::data_corrupted:
        return "data corrupted";
    case Errc::limit_exceeded:
        return "limit exceeded";
    case Errc::resource_exhausted:
        return "resource exhausted";
    case Errc::busy:
        return "busy";
    case Errc::io_error:
        return "I/O error";
    case Errc::connection_refused:
        return "connection refused";
    case Errc::connection_reset:
        return "connection reset";
    case Errc::connection_aborted:
        return "connection aborted";
    case Errc::not_connected:
        return "not connected";
    case Errc::address_in_use:
        return "address in use";
    case Errc::address_not_available:
        return "address not available";
    case Errc::network_unreachable:
        return "network unreachable";
    case Errc::host_unreachable:
        return "host unreachable";
    case Errc::closed:
        return "closed";
    case Errc::timed_out:
        return "timed out";
    case Errc::cancelled:
        return "cancelled";
    case Errc::internal:
        return "internal error";
    }
    return "unknown error";
}

std::string_view to_string(ErrorDomain domain) noexcept {
    switch (domain) {
    case ErrorDomain::none:
        return "none";
    case ErrorDomain::posix:
        return "posix";
    case ErrorDomain::win32:
        return "win32";
    case ErrorDomain::openssl:
        return "openssl";
    case ErrorDomain::sqlite:
        return "sqlite";
    case ErrorDomain::zlib:
        return "zlib";
    }
    return "unknown";
}

Errc errc_from_errno(int error) noexcept {
    // A table rather than a switch: several std::errc values share a number on some platforms
    // (EAGAIN/EWOULDBLOCK, ENOTSUP/EOPNOTSUPP on Linux), which a switch would reject.
    using enum std::errc;
    static constexpr std::array kTable{
        errno_entry(invalid_argument, Errc::invalid_argument),
        errno_entry(bad_file_descriptor, Errc::invalid_argument),
        errno_entry(bad_address, Errc::invalid_argument),
        errno_entry(is_a_directory, Errc::invalid_argument),
        errno_entry(not_a_directory, Errc::invalid_argument),
        errno_entry(not_a_socket, Errc::invalid_argument),
        errno_entry(wrong_protocol_type, Errc::invalid_argument),
        errno_entry(argument_out_of_domain, Errc::out_of_range),
        errno_entry(result_out_of_range, Errc::out_of_range),
        errno_entry(value_too_large, Errc::out_of_range),
        errno_entry(no_such_file_or_directory, Errc::not_found),
        errno_entry(no_such_device, Errc::not_found),
        errno_entry(no_such_device_or_address, Errc::not_found),
        errno_entry(no_such_process, Errc::not_found),
        errno_entry(file_exists, Errc::already_exists),
        errno_entry(permission_denied, Errc::permission_denied),
        errno_entry(operation_not_permitted, Errc::permission_denied),
        errno_entry(read_only_file_system, Errc::permission_denied),
        errno_entry(function_not_supported, Errc::unsupported),
        errno_entry(not_supported, Errc::unsupported),
        errno_entry(operation_not_supported, Errc::unsupported),
        errno_entry(address_family_not_supported, Errc::unsupported),
        errno_entry(protocol_not_supported, Errc::unsupported),
        errno_entry(cross_device_link, Errc::unsupported),
        errno_entry(already_connected, Errc::invalid_state),
        errno_entry(directory_not_empty, Errc::invalid_state),
        errno_entry(illegal_byte_sequence, Errc::parse_error),
        errno_entry(protocol_error, Errc::protocol_error),
        errno_entry(bad_message, Errc::protocol_error),
        errno_entry(file_too_large, Errc::limit_exceeded),
        errno_entry(filename_too_long, Errc::limit_exceeded),
        errno_entry(message_size, Errc::limit_exceeded),
        errno_entry(too_many_links, Errc::limit_exceeded),
        errno_entry(not_enough_memory, Errc::resource_exhausted),
        errno_entry(no_space_on_device, Errc::resource_exhausted),
        errno_entry(too_many_files_open, Errc::resource_exhausted),
        errno_entry(too_many_files_open_in_system, Errc::resource_exhausted),
        errno_entry(no_buffer_space, Errc::resource_exhausted),
        errno_entry(device_or_resource_busy, Errc::busy),
        errno_entry(text_file_busy, Errc::busy),
        errno_entry(resource_unavailable_try_again, Errc::busy),
        errno_entry(operation_would_block, Errc::busy),
        errno_entry(operation_in_progress, Errc::busy),
        errno_entry(connection_already_in_progress, Errc::busy),
        errno_entry(resource_deadlock_would_occur, Errc::busy),
        errno_entry(io_error, Errc::io_error),
        errno_entry(connection_refused, Errc::connection_refused),
        errno_entry(connection_reset, Errc::connection_reset),
        errno_entry(broken_pipe, Errc::connection_reset),
        errno_entry(connection_aborted, Errc::connection_aborted),
        errno_entry(not_connected, Errc::not_connected),
        errno_entry(address_in_use, Errc::address_in_use),
        errno_entry(address_not_available, Errc::address_not_available),
        errno_entry(network_unreachable, Errc::network_unreachable),
        errno_entry(network_down, Errc::network_unreachable),
        errno_entry(network_reset, Errc::connection_reset),
        errno_entry(host_unreachable, Errc::host_unreachable),
        errno_entry(timed_out, Errc::timed_out),
        errno_entry(operation_canceled, Errc::cancelled),
        errno_entry(interrupted, Errc::cancelled),
    };
    for (const ErrnoEntry& entry : kTable) {
        if (static_cast<int>(entry.from) == error) {
            return entry.to;
        }
    }
    return Errc::unknown;
}

Errc errc_from_win32(std::uint32_t error) noexcept {
    return detail::platform_errc_from_win32(error);
}

// ---------------------------------------------------------------------------------------------

Error::Error(Errc code, CopyText /*tag*/, std::string_view description) : Error(code) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): intrusive refcount
    adopt_chain(new detail::ErrorContext(description, true, nullptr, nullptr));
}

Error Error::from_errno(int error) noexcept {
    return Error{errc_from_errno(error), ErrorDomain::posix, error};
}

Error Error::from_win32(std::uint32_t error) noexcept {
    // Win32 codes are DWORDs; HRESULT-style values keep their bit pattern.
    return Error{errc_from_win32(error), ErrorDomain::win32, static_cast<std::int32_t>(error)};
}

Error Error::with_context(std::string_view what) && {
    // Allocated before anything changes hands: if it throws, this error keeps its chain.
    const bool chained = has_chain();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): intrusive refcount
    const auto* const node = new detail::ErrorContext(what, false, chained ? chain() : nullptr,
                                                      chained ? nullptr : text_);
    text_ = nullptr; // the node has the text, or the reference, now
    Error result{code(), domain(), native_};
    result.adopt_chain(node);
    return result;
}

Error Error::with_context(std::string_view what) const& {
    return Error{*this}.with_context(what);
}

std::string Error::message() const {
    std::string text;
    const char* literal = has_chain() ? nullptr : text_;
    for (const detail::ErrorContext* node = has_chain() ? chain() : nullptr; node != nullptr;
         node = node->next()) {
        text.append(node->text());
        if (node->is_description()) {
            return text;
        }
        text.append(": ");
        literal = node->literal();
    }
    if (literal != nullptr) {
        text.append(literal);
        return text;
    }
    std::string native_text;
    if (domain() == ErrorDomain::posix) {
        native_text = std::generic_category().message(native_);
    } else if (domain() == ErrorDomain::win32) {
        native_text = detail::platform_win32_message(static_cast<std::uint32_t>(native_));
    }
    text.append(native_text.empty() ? to_string(code()) : std::string_view{native_text});
    if (domain() != ErrorDomain::none) {
        text.append(std::format(" ({} {})", to_string(domain()), native_));
    }
    return text;
}

} // namespace degitx
