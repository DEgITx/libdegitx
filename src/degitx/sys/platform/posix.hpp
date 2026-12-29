#pragma once

// POSIX helpers shared by the platform sources of degitx::sys. Private.

#include <degitx/core/result.hpp>

#include <fcntl.h>
#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>

namespace degitx::sys::detail {

// A UTF-8 path as a NUL-terminated string; an embedded NUL is an error.
[[nodiscard]] inline Result<std::string> to_c_path(std::string_view path) {
    if (path.find('\0') != std::string_view::npos) {
        return Error{Errc::invalid_argument,
                     std::format("'{}' contains a NUL byte", path.substr(0, path.find('\0')))};
    }
    return std::string(path);
}

// The same for one call, on the stack unless it is long: a question about a file that is asked
// every frame must not allocate.
//
//   detail::CText c_path;
//   DEGITX_TRY(c_path.assign(path));
class CText {
public:
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): the rest is not worth clearing
    CText() noexcept { buffer_[0] = '\0'; }
    CText(const CText&) = delete;
    CText& operator=(const CText&) = delete;
    CText(CText&&) = delete;
    CText& operator=(CText&&) = delete;
    ~CText() = default;

    [[nodiscard]] Status assign(std::string_view text) {
        text_ = buffer_.data();
        buffer_[0] = '\0';
        if (text.size() < buffer_.size() && text.find('\0') == std::string_view::npos) {
            buffer_[text.copy(buffer_.data(), text.size())] = '\0';
            return {};
        }
        DEGITX_TRY_ASSIGN(long_, to_c_path(text));
        text_ = long_.c_str();
        return {};
    }

    [[nodiscard]] const char* c_str() const noexcept { return text_; }

private:
    std::array<char, 260> buffer_; // written up to the terminator only
    std::string long_;
    const char* text_ = buffer_.data();
};

// Calls `call` again while it fails with EINTR.
template <class Call>
auto retry_on_eintr(Call call) {
    for (;;) {
        auto result = call();
        if (result != -1 || errno != EINTR) {
            return result;
        }
    }
}

// open(2) with EINTR retried; new files get `mode` before the umask.
[[nodiscard]] inline int open_fd(const char* path, int flags, mode_t mode = 0) {
    return retry_on_eintr([&] {
        return ::open(path, flags, mode); // NOLINT(cppcoreguidelines-pro-type-vararg)
    });
}

} // namespace degitx::sys::detail
