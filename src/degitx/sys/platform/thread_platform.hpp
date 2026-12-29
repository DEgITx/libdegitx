#pragma once

// Thread steps implemented per platform. Private to degitx::sys.

#include <string_view>

namespace degitx::sys::detail {

// Gives the calling thread's name to the OS, cut further if the OS keeps less. `name` is at most 63
// bytes with a NUL after them and none inside. Best effort.
void set_os_thread_name(std::string_view name) noexcept;

} // namespace degitx::sys::detail
