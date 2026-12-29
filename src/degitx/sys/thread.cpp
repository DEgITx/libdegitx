#include <degitx/core/utf8.hpp>
#include <degitx/sys/platform/thread_platform.hpp>
#include <degitx/sys/thread.hpp>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace degitx::sys {
namespace {

constexpr std::size_t kMaxName = 63;

// Trivially destructible, so the name can be read in thread-exit destructors and crash handlers.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): per-thread by nature
thread_local std::array<char, kMaxName + 1> t_name{};
thread_local std::size_t t_name_size = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

} // namespace

void set_current_thread_name(std::string_view name) {
    const std::string_view kept = utf8_truncate(name.substr(0, name.find('\0')), kMaxName);
    // memmove, not copy: `name` may be what current_thread_name() returned.
    std::char_traits<char>::move(t_name.data(), kept.data(), kept.size());
    t_name[kept.size()] = '\0';
    t_name_size = kept.size();
    detail::set_os_thread_name({t_name.data(), t_name_size});
}

std::string_view current_thread_name() noexcept {
    return {t_name.data(), t_name_size};
}

} // namespace degitx::sys
