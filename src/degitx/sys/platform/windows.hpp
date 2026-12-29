#pragma once

// Windows helpers shared by the platform sources of degitx::sys. Private.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <degitx/core/result.hpp>
#include <degitx/core/utf16.hpp>
#include <degitx/sys/file.hpp>

#include <windows.h>

#include <array>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace degitx::sys::detail {

// A UTF-8 path or name as a NUL-terminated UTF-16 string for the W functions.
[[nodiscard]] inline Result<std::u16string> to_wide(std::string_view text) {
    if (text.find('\0') != std::string_view::npos) {
        return Error{Errc::invalid_argument,
                     std::format("'{}' contains a NUL byte", text.substr(0, text.find('\0')))};
    }
    Result<std::u16string> wide = utf8_to_utf16(text);
    if (!wide) {
        return std::move(wide).error().with_context("'{}'", text);
    }
    return wide;
}

// wchar_t and char16_t have the same size and representation on Windows.
[[nodiscard]] inline const wchar_t* wide_ptr(const std::u16string& text) noexcept {
    return reinterpret_cast<const wchar_t*>(text.c_str());
}
[[nodiscard]] inline wchar_t* wide_ptr(std::u16string& text) noexcept {
    return reinterpret_cast<wchar_t*>(text.data());
}

// The same for one call of a W function, on the stack unless it is long: a question about a file
// that is asked every frame must not allocate.
//
//   detail::WideText wide;
//   DEGITX_TRY(wide.assign(path));
class WideText {
public:
    WideText() noexcept { buffer_[0] = L'\0'; }
    WideText(const WideText&) = delete;
    WideText& operator=(const WideText&) = delete;
    WideText(WideText&&) = delete;
    WideText& operator=(WideText&&) = delete;
    ~WideText() = default;

    [[nodiscard]] Status assign(std::string_view text) {
        text_ = buffer_.data();
        buffer_[0] = L'\0';
        if (text.empty()) {
            return {};
        }
        // UTF-16 never has more units than UTF-8 has bytes.
        if (text.size() < buffer_.size() && text.find('\0') == std::string_view::npos) {
            const int length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                                     static_cast<int>(text.size()), buffer_.data(),
                                                     static_cast<int>(buffer_.size() - 1));
            if (length > 0) {
                buffer_[static_cast<std::size_t>(length)] = L'\0';
                return {};
            }
        }
        DEGITX_TRY_ASSIGN(long_, to_wide(text)); // names what is wrong with an invalid one
        text_ = wide_ptr(std::as_const(long_));
        return {};
    }

    [[nodiscard]] const wchar_t* c_str() const noexcept { return text_; }

private:
    std::array<wchar_t, MAX_PATH> buffer_; // written up to the terminator only
    std::u16string long_;
    const wchar_t* text_ = buffer_.data();
};

[[nodiscard]] inline HANDLE to_handle(NativeHandle handle) noexcept {
    return reinterpret_cast<HANDLE>(handle); // NOLINT(performance-no-int-to-ptr)
}
[[nodiscard]] inline NativeHandle from_handle(HANDLE handle) noexcept {
    return reinterpret_cast<NativeHandle>(handle);
}

// A string value under HKEY_LOCAL_MACHINE; empty if there is none.
[[nodiscard]] inline std::string registry_string(const char* key, const char* name) {
    const std::u16string wide_key(key, key + std::string_view(key).size()); // both are ASCII
    const std::u16string wide_name(name, name + std::string_view(name).size());
    DWORD size = 0; // in bytes, with the terminator
    if (::RegGetValueW(HKEY_LOCAL_MACHINE, wide_ptr(wide_key), wide_ptr(wide_name), RRF_RT_REG_SZ,
                       nullptr, nullptr, &size) != ERROR_SUCCESS) {
        return {};
    }
    std::u16string value(size / sizeof(char16_t), u'\0');
    if (::RegGetValueW(HKEY_LOCAL_MACHINE, wide_ptr(wide_key), wide_ptr(wide_name), RRF_RT_REG_SZ,
                       nullptr, wide_ptr(value), &size) != ERROR_SUCCESS) {
        return {};
    }
    value.resize(std::u16string_view(value.c_str()).size());
    return utf16_to_utf8_lossy(value);
}

// Closes a HANDLE on scope exit.
class UniqueHandle {
public:
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(handle) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&&) = delete;
    UniqueHandle& operator=(UniqueHandle&&) = delete;
    ~UniqueHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(handle_, nullptr); }

private:
    HANDLE handle_;
};

} // namespace degitx::sys::detail
