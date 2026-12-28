#include <degitx/core/utf8.hpp>
#include <degitx/log/platform/console_platform.hpp>

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>

namespace degitx::log::detail {

ConsoleTarget open_console(ConsoleStream stream) noexcept {
    ConsoleTarget target;
    void* const handle = GetStdHandle(stream == ConsoleStream::standard_output ? STD_OUTPUT_HANDLE
                                                                               : STD_ERROR_HANDLE);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return target;
    }
    target.handle = reinterpret_cast<std::uintptr_t>(handle);
    target.valid = true;
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode) != 0) {
        target.wide_console = true;
        // Windows 10 1607+ consoles interpret ANSI sequences once asked to.
        target.terminal = (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0 ||
                          SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
    }
    return target;
}

void write_console(const ConsoleTarget& target, std::string_view text) noexcept {
    if (!target.valid || text.empty()) {
        return;
    }
    auto* const handle =
        reinterpret_cast<HANDLE>(target.handle); // NOLINT(performance-no-int-to-ptr)
    if (!target.wide_console) {
        // A file or a pipe: the UTF-8 bytes as they are.
        while (!text.empty()) {
            DWORD written = 0;
            const auto chunk = static_cast<DWORD>(std::min<std::size_t>(text.size(), 1U << 30U));
            if (WriteFile(handle, text.data(), chunk, &written, nullptr) == 0 || written == 0) {
                return;
            }
            text.remove_prefix(written);
        }
        return;
    }
    // A console shows UTF-8 bytes correctly only under code page 65001; UTF-16 always works. Piece
    // by piece through the stack: writing a line to the console allocates nothing.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): used as far as it is written
    std::array<wchar_t, 2048> wide;
    while (!text.empty()) {
        std::size_t count = 0;
        while (!text.empty() && count + 2 <= wide.size()) { // a pair is never split
            const Utf8Decoded decoded = utf8_decode(text);
            const char32_t code_point = decoded.valid ? decoded.code_point : kReplacementCharacter;
            if (code_point < 0x10000) {
                wide[count++] = static_cast<wchar_t>(code_point);
            } else {
                wide[count++] = static_cast<wchar_t>(0xD800 + ((code_point - 0x10000) >> 10U));
                wide[count++] = static_cast<wchar_t>(0xDC00 + ((code_point - 0x10000) & 0x3FFU));
            }
            text.remove_prefix(decoded.size);
        }
        const wchar_t* rest = wide.data();
        while (count != 0) {
            DWORD written = 0;
            if (WriteConsoleW(handle, rest, static_cast<DWORD>(count), &written, nullptr) == 0 ||
                written == 0) {
                return;
            }
            rest += written;
            count -= written;
        }
    }
}

} // namespace degitx::log::detail
